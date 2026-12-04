#include <stdafx.h>
#include "achievements.h"
#include <deque>
#ifndef LOG_FIRST
#define LOG_FIRST(N, ...) do { static std::atomic<uint32_t> s_count; if (s_count.fetch_add(1) < (N)) LOGFN(__VA_ARGS__); } while (0)
#endif
#include "xam.h"
#include "xdm.h"
#include "function.h"
#include "import_log.h"
#include "kernel_objects.h"
#include "xstatus.h"
#include "xex_loader.h"
#include <hid/hid.h>
#include <cpu/guest_thread.h>
#include "xxHashMap.h"
#include <user/paths.h>
#include <user/config.h>
#include <os/logger.h>

// XAM (xam.xex) imports. Listener/notification, content roots, message box and input code
// are from UnleashedRecomp kernel/xam.cpp; the rest is new for Torchlight's import list.
// Content (saves) lives in <user>/save/<content name>/.

uint32_t RtlImageXexHeaderField(uint32_t headerBase, uint32_t key);

static constexpr uint64_t PLAYER_XUID = 0xE000000000BABE01ull; // offline profile
static constexpr const char* PLAYER_NAME = "Player";

// ---------------------------------------------------------------------------------------
// Overlapped helpers

static uint32_t CompleteOverlapped(XXOVERLAPPED* overlapped, uint32_t result, uint32_t length = 0)
{
    if (!overlapped)
        return result;

    overlapped->Error = result;
    overlapped->Length = length;
    overlapped->dwExtendedError = 0;

    if (overlapped->hEvent)
    {
        if (auto* ev = dynamic_cast<Event*>(ResolveWaitable(overlapped->hEvent)))
            ev->Set();
    }

    return X_ERROR_IO_PENDING;
}

static std::string WideToAscii(const be<uint16_t>* s)
{
    std::string r;
    if (!s)
        return r;
    while (s->get())
    {
        uint16_t c = (s++)->get();
        r.push_back(c < 128 ? char(c) : '?');
    }
    return r;
}

// ---------------------------------------------------------------------------------------
// Notifications (UnleashedRecomp)

struct XamListener : KernelObject
{
    uint64_t areas{};
    std::mutex mutex;
    std::vector<std::tuple<uint32_t, uint32_t>> notifications;

    XamListener();
    ~XamListener();
};

static std::mutex g_listenerMutex;
static std::unordered_set<XamListener*> g_listeners;

XamListener::XamListener()
{
    std::lock_guard lock(g_listenerMutex);
    g_listeners.insert(this);
}

XamListener::~XamListener()
{
    std::lock_guard lock(g_listenerMutex);
    g_listeners.erase(this);
}

uint32_t XamNotifyCreateListener(uint64_t qwAreas)
{
    auto* listener = CreateKernelObject<XamListener>();
    listener->areas = qwAreas;

    // A signed-in profile and a storage device are present from the start.
    listener->notifications.emplace_back(0x0000000A, 1); // XN_SYS_SIGNINCHANGED
    listener->notifications.emplace_back(0x0000000B, 0); // XN_SYS_STORAGEDEVICESCHANGED

    return GetKernelHandle(listener);
}

void XamNotifyEnqueueEvent(uint32_t dwId, uint32_t dwParam)
{
    std::lock_guard lock(g_listenerMutex);
    for (const auto& listener : g_listeners)
    {
        if (((1ull << MSG_AREA(dwId)) & listener->areas) == 0)
            continue;

        std::lock_guard l(listener->mutex);
        listener->notifications.emplace_back(dwId, dwParam);
    }
}

uint32_t XNotifyGetNext(uint32_t hNotification, uint32_t dwMsgFilter, be<uint32_t>* pdwId, be<uint32_t>* pParam)
{
    if (!IsKernelObject(hNotification))
        return false;

    auto* listener = dynamic_cast<XamListener*>(GetKernelObject(hNotification));
    if (!listener)
        return false;

    std::lock_guard lock(listener->mutex);
    for (size_t i = 0; i < listener->notifications.size(); i++)
    {
        auto [id, param] = listener->notifications[i];
        if (dwMsgFilter && id != dwMsgFilter)
            continue;

        if (pdwId) *pdwId = id;
        if (pParam) *pParam = param;
        listener->notifications.erase(listener->notifications.begin() + i);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------------------
// Content roots (UnleashedRecomp) and content

static std::mutex g_rootMutex;
static xxHashMap<std::string> g_rootMap;

static std::string LowerRoot(std::string_view root)
{
    std::string r(root);
    for (auto& c : r) c = char(tolower(uint8_t(c)));
    while (!r.empty() && r.back() == ':') r.pop_back();
    return r;
}

std::string_view XamGetRootPath(const std::string_view& root)
{
    std::lock_guard lock(g_rootMutex);
    const auto result = g_rootMap.find(StringHash(LowerRoot(root)));
    if (result == g_rootMap.end())
        return "";
    return result->second;
}

void XamRootCreate(const std::string_view& root, const std::string_view& path)
{
    std::lock_guard lock(g_rootMutex);
    g_rootMap[StringHash(LowerRoot(root))] = std::string(path);
}

static void XamRootDelete(const std::string_view& root)
{
    std::lock_guard lock(g_rootMutex);
    g_rootMap.erase(StringHash(LowerRoot(root)));
}

static std::filesystem::path ContentPath(const XCONTENT_DATA* data)
{
    std::string name(data->szFileName, strnlen(data->szFileName, sizeof(data->szFileName)));
    if (name.empty())
        name = "unnamed";
    for (auto& c : name)
        if (c == '/' || c == '\\' || c == ':') c = '_';

    auto base = data->dwContentType == XCONTENTTYPE_SAVEDATA ? GetSavePath() : GetUserPath() / fmt::format("content_{:08X}", data->dwContentType.get());
    return base / std::filesystem::path(std::u8string_view((const char8_t*)name.c_str()));
}

// Step 42: old saves are deleted again (they piled up: one 1 MB folder per checkpoint). The game deletes its current
// save and then creates a new one with the time in its name. To never lose progress, the delete only waits here; the
// old folders go once the new save is closed with data in it. At that point every older save of the same kind
// (same last 8 characters of the name, older time in the first 16) is removed too, which also clears saves left
// over from versions that never deleted. Only folder names in the game's own 32-hex-digit format are touched.
namespace
{
    std::mutex g_saveMutex;
    std::vector<std::filesystem::path> g_pendingSaveDeletes;
    std::unordered_map<std::string, std::filesystem::path> g_newSaveByRoot; // lower-case root -> folder just created

    bool IsGameSaveName(const std::string& name)
    {
        return name.size() == 32 && std::all_of(name.begin(), name.end(), [](char c) { return isxdigit((unsigned char)c) != 0; });
    }

    uint64_t FolderDataBytes(const std::filesystem::path& folder)
    {
        std::error_code ec;
        uint64_t bytes = 0;
        for (auto& entry : std::filesystem::directory_iterator(folder, ec))
            if (entry.is_regular_file(ec))
                bytes += entry.file_size(ec);
        return bytes;
    }

    void FinishSave(const std::filesystem::path& folder)
    {
        std::vector<std::filesystem::path> remove;
        {
            std::lock_guard lock(g_saveMutex);
            remove.swap(g_pendingSaveDeletes);
        }
        const std::string name = (const char*)folder.filename().u8string().c_str();
        const uint64_t bytes = FolderDataBytes(folder);
        if (bytes == 0 || !IsGameSaveName(name))
        {
            LOGFN_WARNING("[save] {}: {} bytes written, old saves kept", name, bytes);
            std::lock_guard lock(g_saveMutex);
            g_pendingSaveDeletes.insert(g_pendingSaveDeletes.end(), remove.begin(), remove.end());
            return;
        }

        std::error_code ec;
        for (auto& entry : std::filesystem::directory_iterator(folder.parent_path(), ec))
        {
            const std::string other = (const char*)entry.path().filename().u8string().c_str();
            if (entry.is_directory(ec) && IsGameSaveName(other) && other != name &&
                other.compare(16, 16, name, 16, 16) == 0 && other.compare(0, 16, name, 0, 16) < 0)
                remove.push_back(entry.path());
        }

        size_t removed = 0;
        for (auto& old : remove)
        {
            if (old == folder || !std::filesystem::is_directory(old, ec))
                continue;
            if (std::filesystem::remove_all(old, ec) != static_cast<std::uintmax_t>(-1) && !ec)
                removed++;
            else
                LOGFN_WARNING("[save] could not delete {}: {}", (const char*)old.u8string().c_str(), ec.message());
        }
        LOGFN("[save] {} written ({} bytes), {} old save(s) deleted", name, bytes, removed);
    }
}

uint32_t XamContentCreateEx(uint32_t dwUserIndex, const char* szRootName, const XCONTENT_DATA* pContentData,
    uint32_t dwContentFlags, be<uint32_t>* pdwDisposition, be<uint32_t>* pdwLicenseMask,
    uint32_t dwFileCacheSize, uint64_t uliContentSize, XXOVERLAPPED* pOverlapped)
{
    auto path = ContentPath(pContentData);
    std::error_code ec;
    const bool exists = std::filesystem::is_directory(path, ec);
    const uint32_t mode = dwContentFlags & 0xF;
    uint32_t result = X_ERROR_SUCCESS;
    uint32_t disposition = exists ? XCONTENT_EXISTING : XCONTENT_NEW;

    if (exists && mode == 1) // CREATE_NEW
        result = 183; // ERROR_ALREADY_EXISTS
    else if (!exists && (mode == 3 || mode == 5)) // OPEN_EXISTING / TRUNCATE_EXISTING
        result = X_ERROR_PATH_NOT_FOUND;
    else
    {
        if (!exists)
            std::filesystem::create_directories(path, ec);
        XamRootCreate(szRootName, (const char*)path.u8string().c_str());
        if (pContentData->dwContentType == XCONTENTTYPE_SAVEDATA && (mode == 1 || mode == 2 || mode == 4))
        {
            std::lock_guard lock(g_saveMutex);
            g_newSaveByRoot[LowerRoot(szRootName)] = path;
        }
    }

    LOGFN("XamContentCreateEx(root \"{}\", type {}, name \"{}\", mode {}) -> {} ({})", szRootName, pContentData->dwContentType.get(),
        std::string(pContentData->szFileName, strnlen(pContentData->szFileName, sizeof(pContentData->szFileName))), mode,
        result, (const char*)path.u8string().c_str());

    if (pdwDisposition)
        *pdwDisposition = disposition;
    if (pdwLicenseMask)
        *pdwLicenseMask = 0xFFFFFFFF;

    return CompleteOverlapped(pOverlapped, result);
}

uint32_t XamContentClose(const char* szRootName, XXOVERLAPPED* pOverlapped)
{
    XamRootDelete(szRootName);

    std::filesystem::path created;
    {
        std::lock_guard lock(g_saveMutex);
        auto it = g_newSaveByRoot.find(LowerRoot(szRootName));
        if (it != g_newSaveByRoot.end())
        {
            created = it->second;
            g_newSaveByRoot.erase(it);
        }
    }
    if (!created.empty())
        FinishSave(created);

    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentFlush(const char* szRootName, XXOVERLAPPED* pOverlapped)
{
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentDelete(uint32_t userIndex, const XCONTENT_DATA* pContentData, XXOVERLAPPED* pOverlapped)
{
    const auto path = ContentPath(pContentData);
    std::error_code ec;
    const bool exists = pContentData->dwContentType == XCONTENTTYPE_SAVEDATA && std::filesystem::is_directory(path, ec);
    if (exists)
    {
        std::lock_guard lock(g_saveMutex);
        g_pendingSaveDeletes.push_back(path);
    }
    LOGFN("XamContentDelete(\"{}\") -> {}", std::string(pContentData->szFileName, strnlen(pContentData->szFileName, sizeof(pContentData->szFileName))),
        exists ? "deleted once the new save is written" : "not found");
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS); // as before: the game never sees a failed delete
}

uint32_t XamContentGetCreator(uint32_t userIndex, const XCONTENT_DATA* contentData, be<uint32_t>* isCreator, be<uint64_t>* xuid, XXOVERLAPPED* overlapped)
{
    if (isCreator)
        *isCreator = true;
    if (xuid)
        *xuid = PLAYER_XUID;
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentGetLicenseMask(be<uint32_t>* mask, XXOVERLAPPED* overlapped)
{
    if (mask)
        *mask = 0xFFFFFFFF; // full game, not the trial
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

// ---------------------------------------------------------------------------------------
// Enumerators

struct XamEnumerator : KernelObject
{
    std::vector<uint8_t> items;
    size_t itemSize = 0;
    size_t count = 0;
    size_t position = 0;
    size_t perCall = 1;
    std::vector<uint8_t> extra; // XamCreateEnumeratorHandle private data (guest memory below)
    bool achievements = false;  // Step 38f: XamUserCreateAchievementEnumerator (records + strings, see XamEnumerate)
    uint32_t extraGuest = 0;

    ~XamEnumerator() override
    {
        if (extraGuest)
            g_userHeap.Free(g_memory.Translate(extraGuest));
    }
};

uint32_t XamContentCreateEnumerator(uint32_t dwUserIndex, uint32_t DeviceID, uint32_t dwContentType,
    uint32_t dwContentFlags, uint32_t cItem, be<uint32_t>* pcbBuffer, be<uint32_t>* phEnum)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    e->itemSize = sizeof(XCONTENT_DATA);
    e->perCall = std::max<uint32_t>(cItem, 1);

    std::filesystem::path base = dwContentType == XCONTENTTYPE_SAVEDATA ? GetSavePath() : GetUserPath() / fmt::format("content_{:08X}", dwContentType);
    std::error_code ec;
    for (auto& entry : std::filesystem::directory_iterator(base, ec))
    {
        if (!entry.is_directory(ec))
            continue;
        XCONTENT_DATA data{};
        data.DeviceID = 1;
        data.dwContentType = dwContentType;
        auto name = entry.path().filename().u8string();
        strncpy(data.szFileName, (const char*)name.c_str(), sizeof(data.szFileName) - 1);
        for (size_t i = 0; i < name.size() && i < XCONTENT_MAX_DISPLAYNAME - 1; i++)
            data.szDisplayName[i] = uint8_t(name[i]);
        auto* p = (uint8_t*)&data;
        e->items.insert(e->items.end(), p, p + sizeof(data));
        e->count++;
    }

    LOGFN("XamContentCreateEnumerator(type {}) -> {} items", dwContentType, e->count);

    if (pcbBuffer)
        *pcbBuffer = uint32_t(sizeof(XCONTENT_DATA) * e->perCall);
    *phEnum = GetKernelHandle(e);
    return X_ERROR_SUCCESS;
}

uint32_t XamCreateEnumeratorHandle(uint32_t userIndex, uint32_t appId, uint32_t openMessage, uint32_t closeMessage,
    uint32_t extraSize, uint32_t itemCount, uint32_t flags, be<uint32_t>* handle)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    if (extraSize)
    {
        void* p = g_userHeap.Alloc(extraSize);
        memset(p, 0, extraSize);
        e->extraGuest = g_memory.MapVirtual(p);
    }
    *handle = GetKernelHandle(e);
    return X_ERROR_SUCCESS;
}

uint32_t XamGetPrivateEnumStructureFromHandle(uint32_t handle, be<uint32_t>* out)
{
    if (!IsKernelObject(handle))
        return X_STATUS_INVALID_HANDLE;
    auto* e = dynamic_cast<XamEnumerator*>(GetKernelObject(handle));
    if (!e)
        return X_STATUS_INVALID_HANDLE;
    *out = e->extraGuest;
    return X_STATUS_SUCCESS;
}

uint32_t XamEnumerate(uint32_t hEnum, uint32_t dwFlags, void* pvBuffer, uint32_t cbBuffer, be<uint32_t>* pcItemsReturned, XXOVERLAPPED* pOverlapped)
{
    if (!IsKernelObject(hEnum))
        return X_ERROR_INVALID_PARAMETER;

    auto* e = dynamic_cast<XamEnumerator*>(GetKernelObject(hEnum));
    if (!e)
        return X_ERROR_INVALID_PARAMETER;

    size_t returned = 0;
    // Step 38f: achievements: XACHIEVEMENT_DETAILS records (0x24 bytes: id, label, description, unachieved text
    // (guest pointers to UTF-16 strings, placed after the records in the same buffer), image id, gamerscore, unlock
    // FILETIME, flags (the XDBF flags, | 0x20000 = achieved)).
    if (e->achievements)
    {
        const auto list = Achievements::Details();
        auto wide = [](const std::string& s) {
            std::u16string w;
            for (size_t i = 0; i < s.size(); )
            {
                uint32_t c = uint8_t(s[i]);
                int n = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
                c &= n == 0 ? 0x7F : n == 1 ? 0x1F : n == 2 ? 0x0F : 0x07;
                for (int k = 1; k <= n && i + k < s.size(); k++) c = c << 6 | (uint8_t(s[i + k]) & 0x3F);
                i += n + 1;
                w += c > 0xFFFF ? u'?' : char16_t(c);
            }
            return w;
        };
        auto strBytes = [&](const Achievements::Detail& d) { return (wide(d.name).size() + wide(d.description).size() + wide(d.locked).size() + 3) * 2; };
        size_t n = 0, bytes = 0;
        while (n < e->perCall && e->position + n < list.size() && bytes + 0x24 + strBytes(list[e->position + n]) <= cbBuffer)
            bytes += 0x24 + strBytes(list[e->position + n++]);
        uint8_t* buf = static_cast<uint8_t*>(pvBuffer);
        const uint32_t guestBuf = g_memory.MapVirtual(pvBuffer);
        size_t strOff = n * 0x24;
        auto putStr = [&](const std::string& s) {
            const uint32_t at = guestBuf + uint32_t(strOff);
            for (char16_t c : wide(s)) { *reinterpret_cast<be<uint16_t>*>(buf + strOff) = uint16_t(c); strOff += 2; }
            *reinterpret_cast<be<uint16_t>*>(buf + strOff) = 0; strOff += 2;
            return at;
        };
        for (size_t i = 0; i < n; i++)
        {
            const auto& d = list[e->position + i];
            be<uint32_t>* r = reinterpret_cast<be<uint32_t>*>(buf + i * 0x24);
            r[0] = d.id;
            r[1] = putStr(d.name);
            r[2] = putStr(d.description);
            r[3] = putStr(d.locked);
            r[4] = d.imageId;
            r[5] = d.gamerscore;
            const uint64_t ft = d.unlocked ? (uint64_t(d.unlocked) + 11644473600ull) * 10000000ull : 0;
            r[6] = uint32_t(ft >> 32);
            r[7] = uint32_t(ft);
            r[8] = d.flags | (d.unlocked ? 0x20000u : 0u);
        }
        e->position += n;
        returned = n;
        static int s_logs = 0;
        if (s_logs++ < 4)
            LOGFN("[achievements] the game read {} achievements ({} bytes)", n, strOff);
        if (pcItemsReturned)
            *pcItemsReturned = uint32_t(returned);
        return CompleteOverlapped(pOverlapped, returned ? X_ERROR_SUCCESS : X_ERROR_NO_MORE_FILES, uint32_t(returned));
    }
    while (returned < e->perCall && e->position < e->count && (returned + 1) * e->itemSize <= cbBuffer)
    {
        memcpy((uint8_t*)pvBuffer + returned * e->itemSize, e->items.data() + e->position * e->itemSize, e->itemSize);
        e->position++;
        returned++;
    }

    if (pcItemsReturned)
        *pcItemsReturned = uint32_t(returned);

    uint32_t result = returned ? X_ERROR_SUCCESS : X_ERROR_NO_MORE_FILES;
    return CompleteOverlapped(pOverlapped, result, uint32_t(returned));
}

// XamUserCreateAchievementEnumerator(titleId, userIndex, xuid (64-bit, r5), flags, offset, count, pcbBuffer, phEnum).
// Unimplemented, the game waited ~5 s after Start on the title screen. Step 38f: the game's own list (from its XDBF
// data, kernel/achievements.cpp) with the player's unlocks; with the empty list of before, the game unlocked none.
PPC_FUNC(__imp__XamUserCreateAchievementEnumerator)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    e->itemSize = 0x24;
    e->achievements = true;
    const uint32_t count = ctx.r8.u32;
    e->position = ctx.r7.u32;
    e->perCall = std::max<uint32_t>(1, count);
    e->count = Achievements::Details().size();
    if (auto pcb = reinterpret_cast<be<uint32_t>*>(g_memory.Translate(ctx.r9.u32)); ctx.r9.u32)
        *pcb = std::max<uint32_t>(1, count) * (0x1C + 0x200);
    if (auto ph = reinterpret_cast<be<uint32_t>*>(g_memory.Translate(ctx.r10.u32)); ctx.r10.u32)
        *ph = GetKernelHandle(e);
    LOGFN("XamUserCreateAchievementEnumerator(offset {}, count {}) -> {} achievements", e->position, count, e->count);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
uint32_t XamUserCreateStatsEnumerator(uint32_t titleId, uint32_t userIndex, uint32_t xuidCount, void* xuids,
    uint32_t statSpecCount, void* statSpecs, be<uint32_t>* pcbBuffer, be<uint32_t>* phEnum)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    e->itemSize = 1;
    if (pcbBuffer)
        *pcbBuffer = 0;
    if (phEnum)
        *phEnum = GetKernelHandle(e);
    return X_ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------------------
// Users / profiles

uint32_t XamUserGetSigninState(uint32_t userIndex)
{
    return userIndex == 0 ? 1 : 0; // signed in locally
}

uint32_t XamUserGetSigninInfo(uint32_t userIndex, uint32_t flags, XUSER_SIGNIN_INFO* info)
{
    if (userIndex == 0)
    {
        memset(info, 0, sizeof(*info));
        info->xuid = PLAYER_XUID;
        info->SigninState = 1;
        strcpy(info->Name, PLAYER_NAME);
        return X_ERROR_SUCCESS;
    }

    return X_ERROR_NO_SUCH_USER;
}

uint32_t XamUserGetXUID(uint32_t userIndex, uint32_t type, be<uint64_t>* xuid)
{
    if (userIndex != 0)
        return X_ERROR_NO_SUCH_USER;
    if (xuid)
        *xuid = PLAYER_XUID;
    return X_ERROR_SUCCESS;
}

uint32_t XamUserGetDeviceContext(uint32_t userIndex, uint32_t unk, be<uint32_t>* context)
{
    if (context)
        *context = 0;
    return userIndex == 0 ? X_ERROR_SUCCESS : X_ERROR_NO_SUCH_USER;
}

uint32_t XamWriteGamerTile(uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, XXOVERLAPPED* overlapped)
{
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

// ---------------------------------------------------------------------------------------
// System UI. Nothing is drawn; each call logs and completes immediately.

uint32_t XamShowMessageBoxUI(uint32_t dwUserIndex, be<uint16_t>* wszTitle, be<uint16_t>* wszText, uint32_t cButtons,
    xpointer<be<uint16_t>>* pwszButtons, uint32_t dwFocusButton, uint32_t dwFlags, be<uint32_t>* pResult, XXOVERLAPPED* pOverlapped)
{
    std::string buttons;
    for (uint32_t i = 0; i < cButtons; i++)
        buttons += (i ? " | " : "") + WideToAscii(pwszButtons[i].get());

    LOGFN_WARNING("XamShowMessageBoxUI: \"{}\" / \"{}\" [{}] -> button {}", WideToAscii(wszTitle), WideToAscii(wszText), buttons, dwFocusButton);

    if (pResult)
        *pResult = dwFocusButton;

    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamShowMessageBoxUIEx(uint32_t dwUserIndex, be<uint16_t>* wszTitle, be<uint16_t>* wszText, uint32_t cButtons,
    xpointer<be<uint16_t>>* pwszButtons, uint32_t dwFocusButton, uint32_t dwFlags, uint32_t unknown, be<uint32_t>* pResult, XXOVERLAPPED* pOverlapped)
{
    return XamShowMessageBoxUI(dwUserIndex, wszTitle, wszText, cButtons, pwszButtons, dwFocusButton, dwFlags, pResult, pOverlapped);
}

uint32_t XamShowDeviceSelectorUI(uint32_t userIndex, uint32_t contentType, uint32_t contentFlags, uint64_t totalRequested,
    be<uint32_t>* deviceId, XXOVERLAPPED* overlapped)
{
    LOGFN("XamShowDeviceSelectorUI -> device 1 (hard drive)");
    XamNotifyEnqueueEvent(9, 1);
    if (deviceId)
        *deviceId = 1;
    XamNotifyEnqueueEvent(9, 0);
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

uint32_t XamShowSigninUI(uint32_t paneCount, uint32_t flags)
{
    LOGFN("XamShowSigninUI -> profile \"{}\" already signed in", PLAYER_NAME);
    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    XamNotifyEnqueueEvent(0x0000000A, 1); // XN_SYS_SIGNINCHANGED
    return X_ERROR_SUCCESS;
}

uint32_t XamShowKeyboardUI(uint32_t userIndex, uint32_t flags, be<uint16_t>* defaultText, be<uint16_t>* title, be<uint16_t>* description,
    be<uint16_t>* buffer, uint32_t bufferLength, XXOVERLAPPED* overlapped)
{
    LOGFN_WARNING("XamShowKeyboardUI \"{}\" - keyboard not available, returning the default text", WideToAscii(title));
    if (buffer && bufferLength)
    {
        uint32_t i = 0;
        if (defaultText)
            for (; i + 1 < bufferLength && defaultText[i].get(); i++) buffer[i] = defaultText[i].get();
        buffer[i] = 0;
    }
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

static uint32_t GenericUI(const char* name)
{
    LOGFN_WARNING("{} - system UI is not available (ignored)", name);
    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    return X_ERROR_SUCCESS;
}

uint32_t XamShowAchievementsUI(uint32_t userIndex, uint32_t unk) { return GenericUI("XamShowAchievementsUI"); }
uint32_t XamShowMarketplaceUI(uint32_t userIndex, uint32_t type, uint64_t offerId, uint32_t contentTypes) { return GenericUI("XamShowMarketplaceUI"); }
uint32_t XamShowMessageComposeUI(uint32_t userIndex) { return GenericUI("XamShowMessageComposeUI"); }
uint32_t XamShowGamerCardUIForXUID(uint32_t userIndex, uint64_t xuid) { return GenericUI("XamShowGamerCardUIForXUID"); }

// ---------------------------------------------------------------------------------------
// Input (UnleashedRecomp, keyboard-to-pad mapping removed until there is a window)

// Forgotten Sands imports the 3-argument XamInputGetCapabilities(userIndex, flags, caps); the 4-argument
// layout UnleashedRecomp used is XamInputGetCapabilitiesEx (unk, userIndex, flags, caps).
uint32_t XamInputGetCapabilities(uint32_t userIndex, uint32_t flags, XAMINPUT_CAPABILITIES* caps)
{
    uint32_t result = hid::GetCapabilities(userIndex, caps);

    if (result == ERROR_SUCCESS)
    {
        ByteSwapInplace(caps->Flags);
        ByteSwapInplace(caps->Gamepad.wButtons);
        ByteSwapInplace(caps->Gamepad.sThumbLX);
        ByteSwapInplace(caps->Gamepad.sThumbLY);
        ByteSwapInplace(caps->Gamepad.sThumbRX);
        ByteSwapInplace(caps->Gamepad.sThumbRY);
        ByteSwapInplace(caps->Vibration.wLeftMotorSpeed);
        ByteSwapInplace(caps->Vibration.wRightMotorSpeed);
    }

    return result;
}

uint32_t XamInputGetState(uint32_t userIndex, uint32_t flags, XAMINPUT_STATE* state)
{
    memset(state, 0, sizeof(*state));

    uint32_t result = X_ERROR_DEVICE_NOT_CONNECTED;
    if (userIndex == 0 && hid::IsInputAllowed())
        result = hid::GetState(userIndex, state);

    state->Gamepad.wButtons &= ~hid::g_prohibitedButtons;
    { static std::atomic<uint32_t> s_calls, s_pressed; s_calls++; if (state->Gamepad.wButtons && s_pressed++ < 10) LOGFN("[input] XamInputGetState(user {}): buttons 0x{:04X} (call {})", userIndex, state->Gamepad.wButtons, s_calls.load()); }

    ByteSwapInplace(state->dwPacketNumber);
    ByteSwapInplace(state->Gamepad.wButtons);
    ByteSwapInplace(state->Gamepad.sThumbLX);
    ByteSwapInplace(state->Gamepad.sThumbLY);
    ByteSwapInplace(state->Gamepad.sThumbRX);
    ByteSwapInplace(state->Gamepad.sThumbRY);

    return result;
}

uint32_t XamInputSetState(uint32_t userIndex, uint32_t flags, XAMINPUT_VIBRATION* vibration)
{
    // FS_MUTE (Claude's automated test runs): no rumble on the tester's controller either.
    static const bool s_testRun = [] { const char* m = getenv("FS_MUTE"); return m && *m && *m != '0'; }();
    // Step 37: FS_TEST_RUMBLE_ZERO=1 (test runs): the game's rumble calls go all the way to the controller, but always
    // with both motors at 0 - the cost of the calls can be measured without anything vibrating.
    static const bool s_rumbleZero = getenv("FS_TEST_RUMBLE_ZERO") != nullptr;
    if (!s_rumbleZero && (s_testRun || !hid::IsInputDeviceController() || !Config::Vibration))
        return X_ERROR_SUCCESS;

    ByteSwapInplace(vibration->wLeftMotorSpeed);
    ByteSwapInplace(vibration->wRightMotorSpeed);
    if (s_rumbleZero)
    {
        XAMINPUT_VIBRATION zero{};
        return hid::SetState(userIndex, &zero);
    }

    return hid::SetState(userIndex, vibration);
}

// Forgotten Sands' title screen ("Press START") reads buttons as keystrokes: report pad 0 button
// presses/releases as XINPUT_KEYSTROKE events (VirtualKey, Unicode, Flags, UserIndex, HidCode).
uint32_t XamInputGetKeystrokeEx(be<uint32_t>* userIndex, uint32_t flags, void* keystroke)
{
    struct Keystroke { be<uint16_t> virtualKey; be<uint16_t> unicode; be<uint16_t> flags; uint8_t userIndex; uint8_t hidCode; };
    static const std::pair<uint16_t, uint16_t> keys[] =
    {
        { XAMINPUT_GAMEPAD_A, 0x5800 }, { XAMINPUT_GAMEPAD_B, 0x5801 }, { XAMINPUT_GAMEPAD_X, 0x5802 }, { XAMINPUT_GAMEPAD_Y, 0x5803 },
        { XAMINPUT_GAMEPAD_RIGHT_SHOULDER, 0x5804 }, { XAMINPUT_GAMEPAD_LEFT_SHOULDER, 0x5805 },
        { XAMINPUT_GAMEPAD_DPAD_UP, 0x5810 }, { XAMINPUT_GAMEPAD_DPAD_DOWN, 0x5811 }, { XAMINPUT_GAMEPAD_DPAD_LEFT, 0x5812 },
        { XAMINPUT_GAMEPAD_DPAD_RIGHT, 0x5813 }, { XAMINPUT_GAMEPAD_START, 0x5814 }, { XAMINPUT_GAMEPAD_BACK, 0x5815 },
        { XAMINPUT_GAMEPAD_LEFT_THUMB, 0x5816 }, { XAMINPUT_GAMEPAD_RIGHT_THUMB, 0x5817 },
    };
    static std::mutex s_mutex;
    static uint16_t s_previous;
    static std::deque<std::pair<uint16_t, uint16_t>> s_queue; // (virtual key, flags)

    std::lock_guard lock(s_mutex);
    {
        static std::set<uint64_t> s_seenCalls;
        const uint64_t key = (uint64_t(flags) << 32) | (userIndex ? uint32_t(*userIndex) : 0xDEADu);
        if (s_seenCalls.insert(key).second)
            LOGFN("[input] XamInputGetKeystrokeEx caller: user {} flags 0x{:X}", userIndex ? int64_t(uint32_t(*userIndex)) : -1, flags);
    }
    if (userIndex && *userIndex != 0 && *userIndex != 0xFF)
        return X_ERROR_DEVICE_NOT_CONNECTED;

    // The game only asks for KEYBOARD keystrokes (flags 0x40000002: XINPUT_FLAG_KEYBOARD). Feeding it pad
    // buttons made its keyboard device look "used last", so the text showed PC bindings: "{CtlRStick}" had
    // no icon. A real console returns no pad keystrokes for this request. FS_PAD_KEYSTROKES=1: old behaviour.
    static const bool s_padKeystrokes = getenv("FS_PAD_KEYSTROKES") != nullptr;
    if (!(flags & 1) && !s_padKeystrokes)
        return X_ERROR_EMPTY;

    XAMINPUT_STATE state{};
    if (hid::IsInputAllowed() && hid::GetState(0, &state) == X_ERROR_SUCCESS)
    {
        const uint16_t now = state.Gamepad.wButtons & ~hid::g_prohibitedButtons;
        const uint16_t changed = now ^ s_previous;
        for (auto& [button, vk] : keys)
            if (changed & button)
                s_queue.emplace_back(vk, (now & button) ? 1 : 2); // XINPUT_KEYSTROKE_KEYDOWN / KEYUP
        s_previous = now;
    }

    if (s_queue.empty())
        return X_ERROR_EMPTY;
    LOG_FIRST(10, "[input] keystroke 0x{:04X} flags {}", s_queue.front().first, s_queue.front().second);

    auto* k = reinterpret_cast<Keystroke*>(keystroke);
    memset(k, 0, sizeof(*k));
    k->virtualKey = s_queue.front().first;
    k->flags = s_queue.front().second;
    k->userIndex = 0;
    s_queue.pop_front();
    if (userIndex)
        *userIndex = 0;
    return X_ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------------------
// Messages, loader, memory, misc

uint32_t XMsgInProcessCall(uint32_t app, uint32_t message, be<uint32_t>* param1, be<uint32_t>* param2)
{
    LOG_ONCE("XMsgInProcessCall(app 0x{:X}, msg 0x{:X}) (first call; later ones not logged)", app, message);
    if (message == 0x7001B && param1)
    {
        uint32_t* ptr = (uint32_t*)g_memory.Translate(param1[1]);
        ptr[0] = 0;
        ptr[1] = 0;
    }
    return 0;
}

// Step 38f: XUserWriteAchievements = message 0xB0008 to the XGI app (0xFB): { count, pointer to { user, id }[count] }
static void XMsgAchievements(uint32_t app, uint32_t message, void* buffer, uint32_t bufferSize)
{
    static std::set<uint64_t> s_seen;
    static std::mutex s_m;
    { std::lock_guard l(s_m); if (s_seen.insert(uint64_t(app) << 32 | message).second) LOGFN("[xmsg] app 0x{:X} message 0x{:X} ({} bytes) seen", app, message, bufferSize); }
    if (app == 0xFB && message == 0xB0008 && buffer != nullptr && bufferSize >= 8)
    {
        auto* b = static_cast<be<uint32_t>*>(buffer);
        Achievements::Write(b[0], b[1]);
    }
}

uint32_t XMsgStartIORequest(uint32_t app, uint32_t message, XXOVERLAPPED* overlapped, void* buffer, uint32_t bufferSize)
{
    LOG_ONCE("XMsgStartIORequest(app 0x{:X}, msg 0x{:X}) (first call; later ones not logged)", app, message);
    XMsgAchievements(app, message, buffer, bufferSize);
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

// Forgotten Sands: the Ex version (one extra flags argument) - completes the same way.
uint32_t XMsgStartIORequestEx(uint32_t app, uint32_t message, XXOVERLAPPED* overlapped, void* buffer, uint32_t bufferSize, uint32_t flags)
{
    LOG_ONCE("XMsgStartIORequestEx(app 0x{:X}, msg 0x{:X}) (first call; later ones not logged)", app, message);
    XMsgAchievements(app, message, buffer, bufferSize);
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

// Forgotten Sands: profile settings. Step 41 (GitHub Android #7, "Purchased Skill Tree Upgrades Are Not Saved
// Between Sessions"): the game writes profile settings (XamUserWriteProfileSettings) right before every checkpoint
// save and reads them back when it starts. That import used to be a stub that threw the data away, and every read
// answered "not set", so whatever the game keeps there was lost at every restart. They are now kept per user folder
// in <user>/profile_settings.bin and given back on the next read (the 360 keeps them in the Xbox profile).
// X_USER_PROFILE_SETTING (0x28 bytes): +0 from (0 = not set, 1 = default, 2 = title), +8 user index (or xuid, 8),
// +0x10 setting id, +0x18 X_USER_DATA (type byte; value at +0x20: int / int64 / double / float / filetime, or for
// unicode (4) and binary (6) { size, guest pointer }). Setting id bits: type << 28 | max size << 16 | number.
namespace
{
    struct ProfileSetting
    {
        uint8_t type = 0;
        std::vector<uint8_t> value; // binary / unicode: the data; other types: the 8 raw bytes at +0x20
    };

    std::mutex g_profileMutex;
    std::map<uint32_t, ProfileSetting> g_profileSettings;
    bool g_profileLoaded = false;

    std::filesystem::path ProfileSettingsPath() { return GetUserPath() / "profile_settings.bin"; }

    bool ProfileTypeHasBuffer(uint8_t type) { return type == 4 || type == 6; }

    void LoadProfileSettingsLocked()
    {
        if (g_profileLoaded)
            return;
        g_profileLoaded = true;
        std::ifstream in(ProfileSettingsPath(), std::ios::binary);
        if (!in)
            return;
        char magic[4]{};
        uint32_t count = 0;
        in.read(magic, 4);
        in.read(reinterpret_cast<char*>(&count), 4);
        if (!in || memcmp(magic, "FSPS", 4) != 0 || count > 4096)
        {
            LOGN_WARNING("[profile] profile_settings.bin is not readable, ignored");
            return;
        }
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t id = 0, size = 0;
            ProfileSetting s;
            in.read(reinterpret_cast<char*>(&id), 4);
            in.read(reinterpret_cast<char*>(&s.type), 1);
            in.read(reinterpret_cast<char*>(&size), 4);
            if (!in || size > 0x10000)
                break;
            s.value.resize(size);
            in.read(reinterpret_cast<char*>(s.value.data()), size);
            if (!in)
                break;
            g_profileSettings[id] = std::move(s);
        }
        LOGFN("[profile] {} profile settings loaded", g_profileSettings.size());
    }

    void SaveProfileSettingsLocked()
    {
        const auto path = ProfileSettingsPath();
        auto tmp = path;
        tmp += ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                LOGN_ERROR("[profile] cannot write profile_settings.bin");
                return;
            }
            const uint32_t count = uint32_t(g_profileSettings.size());
            out.write("FSPS", 4);
            out.write(reinterpret_cast<const char*>(&count), 4);
            for (const auto& [id, s] : g_profileSettings)
            {
                const uint32_t size = uint32_t(s.value.size());
                out.write(reinterpret_cast<const char*>(&id), 4);
                out.write(reinterpret_cast<const char*>(&s.type), 1);
                out.write(reinterpret_cast<const char*>(&size), 4);
                out.write(reinterpret_cast<const char*>(s.value.data()), size);
            }
            if (!out)
            {
                LOGN_ERROR("[profile] writing profile_settings.bin failed");
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec)
            LOGFN_ERROR("[profile] cannot replace profile_settings.bin: {}", ec.message());
    }
}

uint32_t XamUserReadProfileSettings(uint32_t titleId, uint32_t userIndex, uint32_t xuidCount, be<uint64_t>* xuids,
    uint32_t settingCount, be<uint32_t>* settingIds, be<uint32_t>* bufferSize, uint8_t* buffer)
{
    // 9th argument (overlapped) is on the stack.
    auto& ctx = *GetPPCContext();
    auto* overlapped = reinterpret_cast<XXOVERLAPPED*>(g_memory.Translate(*reinterpret_cast<be<uint32_t>*>(g_memory.Translate(ctx.r1.u32 + 0x54))));
    if (bufferSize == nullptr)
        return X_ERROR_INVALID_PARAMETER;

    // Like the real XAM: room for every setting plus the largest data each binary / unicode setting can hold.
    uint32_t needed = 8 + settingCount * 0x28;
    for (uint32_t i = 0; settingIds && i < settingCount; i++)
    {
        const uint32_t id = settingIds[i];
        if (ProfileTypeHasBuffer(uint8_t(id >> 28)))
            needed += (id >> 16) & 0xFFF;
    }
    if (buffer == nullptr || *bufferSize < needed)
    {
        LOG_FIRST(4, "[profile] XamUserReadProfileSettings: {} settings, buffer {} < {} needed", settingCount, bufferSize ? uint32_t(*bufferSize) : 0u, needed);
        *bufferSize = needed;
        return 0x7A; // ERROR_INSUFFICIENT_BUFFER
    }

    std::lock_guard lock(g_profileMutex);
    LoadProfileSettingsLocked();
    memset(buffer, 0, needed);
    auto header = reinterpret_cast<be<uint32_t>*>(buffer);
    header[0] = settingCount;
    header[1] = g_memory.MapVirtual(buffer + 8);
    uint32_t extra = 8 + settingCount * 0x28;
    uint32_t found = 0;
    for (uint32_t i = 0; i < settingCount; i++)
    {
        uint8_t* s = buffer + 8 + i * 0x28;
        const uint32_t id = settingIds ? uint32_t(settingIds[i]) : 0;
        *reinterpret_cast<be<uint32_t>*>(s + 0x08) = userIndex;
        *reinterpret_cast<be<uint32_t>*>(s + 0x10) = id;
        const auto it = g_profileSettings.find(id);
        if (it == g_profileSettings.end())
            continue; // from 0 = not set: the game uses its default
        const auto& stored = it->second;
        *reinterpret_cast<be<uint32_t>*>(s + 0x00) = 2; // from the title
        s[0x18] = stored.type;
        if (ProfileTypeHasBuffer(stored.type))
        {
            const uint32_t room = (id >> 16) & 0xFFF;
            const uint32_t size = std::min<uint32_t>(uint32_t(stored.value.size()), room);
            memcpy(buffer + extra, stored.value.data(), size);
            *reinterpret_cast<be<uint32_t>*>(s + 0x20) = size;
            *reinterpret_cast<be<uint32_t>*>(s + 0x24) = g_memory.MapVirtual(buffer + extra);
            extra += room;
        }
        else
        {
            memcpy(s + 0x20, stored.value.data(), std::min<size_t>(stored.value.size(), 8));
        }
        found++;
    }
    LOG_FIRST(8, "[profile] XamUserReadProfileSettings: {} settings asked, {} stored ones given back", settingCount, found);
    if (g_memory.MapVirtual(overlapped) != 0 && overlapped != reinterpret_cast<XXOVERLAPPED*>(g_memory.base))
        return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
    return X_ERROR_SUCCESS;
}

uint32_t XamUserWriteProfileSettings(uint32_t titleId, uint32_t userIndex, uint32_t settingCount, uint8_t* settings, XXOVERLAPPED* overlapped)
{
    if (settings == nullptr || settingCount > 1024)
        return CompleteOverlapped(overlapped, X_ERROR_INVALID_PARAMETER);

    std::lock_guard lock(g_profileMutex);
    LoadProfileSettingsLocked();
    for (uint32_t i = 0; i < settingCount; i++)
    {
        const uint8_t* s = settings + i * 0x28;
        const uint32_t id = *reinterpret_cast<const be<uint32_t>*>(s + 0x10);
        ProfileSetting value;
        value.type = s[0x18];
        if (ProfileTypeHasBuffer(value.type))
        {
            const uint32_t size = *reinterpret_cast<const be<uint32_t>*>(s + 0x20);
            const uint32_t ptr = *reinterpret_cast<const be<uint32_t>*>(s + 0x24);
            const uint32_t room = (id >> 16) & 0xFFF;
            if (ptr == 0 || size > room)
            {
                LOG_FIRST(8, "[profile] XamUserWriteProfileSettings: setting 0x{:08X} type {} size {} (room {}) not stored", id, value.type, size, room);
                continue;
            }
            const auto* data = static_cast<const uint8_t*>(g_memory.Translate(ptr));
            value.value.assign(data, data + size);
        }
        else
        {
            value.value.assign(s + 0x20, s + 0x28);
        }
        LOG_FIRST(24, "[profile] XamUserWriteProfileSettings: setting 0x{:08X} type {} {} bytes", id, value.type, value.value.size());
        g_profileSettings[id] = std::move(value);
    }
    SaveProfileSettingsLocked();
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

uint32_t XMsgCancelIORequest(XXOVERLAPPED* overlapped, uint32_t wait)
{
    return 0;
}

uint32_t XamAlloc(uint32_t flags, uint32_t size, be<uint32_t>* out)
{
    void* p = g_userHeap.Alloc(size);
    if (!p)
        return X_ERROR_FUNCTION_FAILED;
    memset(p, 0, size);
    *out = g_memory.MapVirtual(p);
    return X_ERROR_SUCCESS;
}

uint32_t XamFree(uint32_t address)
{
    if (address)
        g_userHeap.Free(g_memory.Translate(address));
    return X_ERROR_SUCCESS;
}

void XamLoaderLaunchTitle(const char* name, uint32_t flags)
{
    LOGFN("XamLoaderLaunchTitle(\"{}\") - the game wants to launch another title; exiting", name ? name : "");
    os::logger::Flush();
    std::_Exit(0);
}

void XamLoaderTerminateTitle()
{
    LOGFN("XamLoaderTerminateTitle - the game quit");
    os::logger::Flush();
    std::_Exit(0);
}

uint32_t XamGetExecutionId(be<uint32_t>* info)
{
    *info = RtlImageXexHeaderField(g_xex.headerGuest, 0x00040006); // XEX_HEADER_EXECUTION_INFO
    return X_STATUS_SUCCESS;
}

uint32_t XamGetSystemVersion() { return 0x20449700; }
uint32_t XGetAVPack() { return 6; }               // HDMI
uint32_t XGetGameRegion() { return 0x00FF; }      // NTSC-U
uint32_t XGetLanguage() { return Config::Language; }

uint32_t XamSessionCreateHandle(be<uint32_t>* handle)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    *handle = GetKernelHandle(e);
    return X_STATUS_SUCCESS;
}

uint32_t XamSessionRefObjByHandle(uint32_t handle, be<uint32_t>* object)
{
    if (object)
        *object = handle;
    return X_STATUS_SUCCESS;
}

GUEST_IMPORT(XamNotifyCreateListener, XamNotifyCreateListener);
GUEST_IMPORT(XNotifyGetNext, XNotifyGetNext);
GUEST_IMPORT(XamContentCreateEx, XamContentCreateEx);
GUEST_IMPORT(XamContentClose, XamContentClose);
GUEST_IMPORT(XamContentFlush, XamContentFlush);
GUEST_IMPORT(XamContentDelete, XamContentDelete);
GUEST_IMPORT(XamContentGetCreator, XamContentGetCreator);
GUEST_IMPORT(XamContentGetLicenseMask, XamContentGetLicenseMask);
GUEST_IMPORT(XamContentCreateEnumerator, XamContentCreateEnumerator);
GUEST_IMPORT(XamCreateEnumeratorHandle, XamCreateEnumeratorHandle);
GUEST_IMPORT(XamGetPrivateEnumStructureFromHandle, XamGetPrivateEnumStructureFromHandle);
GUEST_IMPORT(XamEnumerate, XamEnumerate);
GUEST_IMPORT(XamUserCreateStatsEnumerator, XamUserCreateStatsEnumerator);
GUEST_IMPORT(XamUserGetSigninState, XamUserGetSigninState);
GUEST_IMPORT(XamUserGetSigninInfo, XamUserGetSigninInfo);
GUEST_IMPORT(XamUserGetXUID, XamUserGetXUID);
GUEST_IMPORT(XamUserGetDeviceContext, XamUserGetDeviceContext);
GUEST_IMPORT(XamWriteGamerTile, XamWriteGamerTile);
GUEST_IMPORT(XamShowMessageBoxUI, XamShowMessageBoxUI);
GUEST_IMPORT(XamShowMessageBoxUIEx, XamShowMessageBoxUIEx);
GUEST_IMPORT(XamShowDeviceSelectorUI, XamShowDeviceSelectorUI);
GUEST_IMPORT(XamShowSigninUI, XamShowSigninUI);
GUEST_IMPORT(XamShowKeyboardUI, XamShowKeyboardUI);
GUEST_IMPORT(XamShowAchievementsUI, XamShowAchievementsUI);
GUEST_IMPORT(XamShowMarketplaceUI, XamShowMarketplaceUI);
GUEST_IMPORT(XamShowMessageComposeUI, XamShowMessageComposeUI);
GUEST_IMPORT(XamShowGamerCardUIForXUID, XamShowGamerCardUIForXUID);
GUEST_IMPORT(XamInputGetCapabilities, XamInputGetCapabilities);
GUEST_IMPORT(XamInputGetState, XamInputGetState);
GUEST_IMPORT(XamInputSetState, XamInputSetState);
GUEST_IMPORT(XamInputGetKeystrokeEx, XamInputGetKeystrokeEx);
GUEST_IMPORT(XMsgInProcessCall, XMsgInProcessCall);
GUEST_IMPORT(XMsgStartIORequest, XMsgStartIORequest);
GUEST_IMPORT(XMsgStartIORequestEx, XMsgStartIORequestEx);
GUEST_IMPORT(XamUserReadProfileSettings, XamUserReadProfileSettings);
GUEST_IMPORT(XamUserWriteProfileSettings, XamUserWriteProfileSettings);
GUEST_IMPORT(XMsgCancelIORequest, XMsgCancelIORequest);
GUEST_IMPORT(XamAlloc, XamAlloc);
GUEST_IMPORT(XamFree, XamFree);
GUEST_IMPORT(XamLoaderLaunchTitle, XamLoaderLaunchTitle);
GUEST_IMPORT(XamLoaderTerminateTitle, XamLoaderTerminateTitle);
GUEST_IMPORT(XamGetExecutionId, XamGetExecutionId);
GUEST_IMPORT(XamGetSystemVersion, XamGetSystemVersion);
GUEST_IMPORT(XGetAVPack, XGetAVPack);
GUEST_IMPORT(XGetGameRegion, XGetGameRegion);
GUEST_IMPORT(XGetLanguage, XGetLanguage);
GUEST_IMPORT(XamSessionCreateHandle, XamSessionCreateHandle);
GUEST_IMPORT(XamSessionRefObjByHandle, XamSessionRefObjByHandle);

// ---------------------------------------------------------------------------------------
// Networking (xam NetDll_*): no network. Everything fails cleanly, logged once.
// The first argument of every NetDll call is the caller type.

constexpr uint32_t SOCKET_ERROR_VALUE = 0xFFFFFFFF;
constexpr uint32_t X_WSAENETDOWN = 10050;

GUEST_IMPORT_STUB(NetDll_WSAStartup, 0);
// Forgotten Sands (no network play on PC)
GUEST_IMPORT_STUB(NetDll_WSACreateEvent, 0);
GUEST_IMPORT_STUB(NetDll_WSAResetEvent, 1);
GUEST_IMPORT_STUB(XNotifyPositionUI, 0);
GUEST_IMPORT_STUB(NetDll_WSACleanup, 0);
GUEST_IMPORT_STUB(NetDll_WSAGetLastError, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_socket, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_closesocket, 0);
GUEST_IMPORT_STUB(NetDll_ioctlsocket, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_setsockopt, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_bind, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_connect, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_listen, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_accept, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_select, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_recv, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_send, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_inet_addr, 0xFFFFFFFF);
GUEST_IMPORT_STUB(NetDll___WSAFDIsSet, 0);
GUEST_IMPORT_STUB(NetDll_XNetStartup, 0);
GUEST_IMPORT_STUB(NetDll_XNetCleanup, 0);
GUEST_IMPORT_STUB(NetDll_XNetServerToInAddr, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_XNetUnregisterInAddr, 0);
GUEST_IMPORT_STUB(NetDll_XNetConnect, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_XNetGetConnectStatus, 3); // XNET_CONNECT_STATUS_LOST
GUEST_IMPORT_STUB(NetDll_XNetDnsLookup, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_XNetDnsRelease, 0);

// int XNetInAddrToString(caller, IN_ADDR ina, char* buffer, int length)
PPC_FUNC(__imp__NetDll_XNetInAddrToString)
{
    static std::atomic<bool> s_logged;
    if (!s_logged.exchange(true)) ImportStub("NetDll_XNetInAddrToString", 0);
    uint32_t addr = ctx.r4.u32;
    char* buffer = ctx.r5.u32 ? (char*)g_memory.Translate(ctx.r5.u32) : nullptr;
    if (buffer && ctx.r6.u32)
        snprintf(buffer, ctx.r6.u32, "%u.%u.%u.%u", addr >> 24, (addr >> 16) & 0xFF, (addr >> 8) & 0xFF, addr & 0xFF);
    ctx.r3.u64 = 0;
}
