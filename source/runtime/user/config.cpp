#include <stdafx.h>
#include "config.h"
#include <os/logger.h>
#include <hid/hid.h>
#include <regex>
#ifdef _WIN32
#include <shlobj.h>
#endif

static const char* DefaultConfigText =
    "# Forgotten Sands Recompiled settings. Edit with Notepad; changes apply at the next start.\n"
    "# Delete this file to get the default settings back.\n"
    "# game_path: folder with the unpacked game disc (default.xex and the disc's other files). Never written to.\n"
    "# Leave empty to use the 'game' folder next to the exe (made from your disc image at the first start).\n"
    "game_path = \"\"\n"
    "# xex_path: leave empty for <game_path>/default.xex\n"
    "xex_path = \"\"\n"
    "# user_path: writable folder for saves/cache. Empty = 'user' folder next to the exe.\n"
    "user_path = \"\"\n"
    "language = 1\n"
    "trace_imports = true\n"
    "log_file_access = true\n"
    "verbose = false\n"
    "window = true\n"
    "master_volume = 1.0\n"
    "surround = false\n"
    "vibration = true\n"
    "# vsync: true = FIFO present mode (no tearing). fps_limit: frame cap (120 default, 60 = console rate, 0 = uncapped; game speed is the same at any rate)\n"
    "vsync = true\n"
#ifdef __ANDROID__
    "fps_limit = 60\n" // Step 37: handhelds - 60 holds in the level on the Odin 3, 120 does not
#else
    "fps_limit = 120\n"
#endif
    "# player_name / pet_name: text the on-screen keyboard returns for the hero / pet name. Empty = keep the game's default.\n"
    "player_name = \"\"\n"
    "pet_name = \"\"\n"
    "# background_input: let a controller work while the window is not focused\n"
    "background_input = false\n"
    "\n"
    "# --- Display (PC settings menu) ---\n"
    "# resolution: \"auto\" (= window / screen size, default), \"native\" (desktop resolution), \"1280x720\", \"1920x1080\",\n"
    "# \"2560x1440\", \"3840x2160\" (any WxH), or \"custom\" (uses resolution_scale_x / resolution_scale_y).\n"
    "# The game keeps its 1280x720 layout; every render target is scaled per axis (like Xenia's draw_resolution_scale).\n"
    "resolution = \"auto\"\n"
    "resolution_scale_x = 1.5\n"
    "resolution_scale_y = 1.5\n"
    "# display_mode: \"windowed\", \"borderless\" (borderless fullscreen) or \"fullscreen\" (exclusive, changes the monitor mode).\n"
    "# Alt+Enter toggles windowed / fullscreen. fullscreen_refresh: Hz for exclusive fullscreen (0 = desktop rate).\n"
    "display_mode = \"borderless\"\n" // Step 28: borderless fullscreen by default (the tester)
    "fullscreen_refresh = 0\n"
    "# window_width / window_height: window size in windowed mode (0 = automatic). The window can be resized with the mouse.\n"
    "window_width = 0\n"
    "window_height = 0\n"
    "# antialiasing: \"off\", \"fxaa\" (FXAA quality preset 12) or \"fxaa_extreme\" (FXAA 3.11 quality preset 39)\n"
    "antialiasing = \"fxaa_extreme\"\n"
#ifdef __ANDROID__
    "# button_style: pictures of the buttons in the game's texts: \"odin\" (A right, B bottom, X top, Y left, like the\n"
    "# AYN Odin's own buttons), \"xbox\" (A bottom, B right, X left, Y top) or \"playstation\". pc_strings: PC wording.\n"
    "button_style = \"odin\"\n"
#else
    "# button_style: pictures of the buttons in the game's texts: \"auto\" (Xbox buttons with an Xbox controller,\n"
    "# PlayStation buttons with a DualShock / DualSense or other controller), \"xbox\" or \"playstation\".\n"
    "# pc_strings: PC wording.\n"
    "button_style = \"auto\"\n"
#endif
    "pc_strings = true\n"
#ifndef __ANDROID__
    "\n"
    "# --- Achievements ---\n"
    "# reset_achievements: true = all achievements are cleared at the next start (the unlocks in\n"
    "# achievements/unlocked.txt in the save folder; your game saves are not touched). It turns back to false by itself.\n"
    "reset_achievements = false\n"
#endif
    ;

// Accepts "1920x1080", "1920*1080", "1080p", "1440p", "4k", "2160p", "720p".
static bool ParseResolution(std::string s, uint32_t& w, uint32_t& h)
{
    for (auto& c : s) c = char(tolower(uint8_t(c)));
    if (s == "720p") { w = 1280; h = 720; return true; }
    if (s == "1080p") { w = 1920; h = 1080; return true; }
    if (s == "1440p") { w = 2560; h = 1440; return true; }
    if (s == "4k" || s == "2160p") { w = 3840; h = 2160; return true; }
    unsigned a = 0, b = 0;
    if (sscanf(s.c_str(), "%u%*[x* ]%u", &a, &b) == 2 && a >= 320 && b >= 180 && a <= 7680 && b <= 4320)
    {
        w = a; h = b;
        return true;
    }
    return false;
}

void Config::SetResolution(const std::string& text)
{
    std::string s = text;
    for (auto& c : s) c = char(tolower(uint8_t(c)));
    uint32_t w, h;
    // Step 30: the usual names (720p ... 4k) as fixed render sizes.
    if (s == "720p") s = "1280x720";
    else if (s == "1080p" || s == "fullhd") s = "1920x1080";
    else if (s == "1440p" || s == "2k") s = "2560x1440";
    else if (s == "2160p" || s == "4k" || s == "uhd") s = "3840x2160";
    if (s == "auto" || s == "window") Resolution = ResolutionMode::Auto;
    else if (s == "native" || s == "desktop") Resolution = ResolutionMode::Native;
    else if (s == "custom" || s == "scale") Resolution = ResolutionMode::Custom;
    else if (ParseResolution(s, w, h))
    {
        Resolution = ResolutionMode::Fixed;
        RenderWidth = w;
        RenderHeight = h;
    }
    else
    {
        LOGFN_WARNING("Unknown resolution '{}' (auto / native / custom / WxH)", text);
    }
}

std::string Config::ResolutionText(ResolutionMode mode, uint32_t w, uint32_t h)
{
    switch (mode)
    {
    case ResolutionMode::Auto: return "auto";
    case ResolutionMode::Native: return "native";
    case ResolutionMode::Custom: return "custom";
    default: return fmt::format("{}x{}", w, h);
    }
}

void Config::SetAntiAliasing(const std::string& text)
{
    std::string s = text;
    for (auto& c : s) c = char(tolower(uint8_t(c)));
    if (s == "off" || s == "none" || s == "false") AntiAliasingMode = AntiAliasing::Off;
    else if (s == "fxaa") AntiAliasingMode = AntiAliasing::Fxaa;
    else if (s == "fxaa_extreme" || s == "extreme") AntiAliasingMode = AntiAliasing::FxaaExtreme;
    else LOGFN_WARNING("Unknown antialiasing '{}' (off / fxaa / fxaa_extreme)", text);
}

const char* Config::AntiAliasingText(AntiAliasing mode)
{
    return mode == AntiAliasing::Off ? "off" : mode == AntiAliasing::Fxaa ? "fxaa" : "fxaa_extreme";
}

void Config::SetButtonStyle(const std::string& text)
{
    std::string s = text;
    for (auto& c : s) c = char(tolower(uint8_t(c)));
    if (s == "playstation" || s == "ps" || s == "dualsense" || s == "ps5" || s == "ps4") Buttons = ButtonStyle::PlayStation;
    else if (s == "xbox") Buttons = ButtonStyle::Xbox;
    else if (s == "odin" || s == "nintendo" || s == "switch" || s == "handheld") Buttons = ButtonStyle::Odin;
    else if (s == "auto" || s == "automatic") Buttons = ButtonStyle::Auto;
    else LOGFN_WARNING("Unknown button_style '{}' (auto / playstation / xbox / odin)", text);
}

Config::ButtonStyle Config::EffectiveButtonStyle()
{
    static const ButtonStyle s_chosen = []
    {
        ButtonStyle style = Buttons;
        if (getenv("FS_XBOX_ICONS")) style = ButtonStyle::Xbox;
        if (const char* e = getenv("FS_BUTTON_STYLE"))
            style = !strcmp(e, "xbox") ? ButtonStyle::Xbox : !strcmp(e, "odin") ? ButtonStyle::Odin : !strcmp(e, "auto") ? ButtonStyle::Auto : ButtonStyle::PlayStation;
        LOGFN("[input] button pictures: {}", ButtonStyleText(style));
        return style;
    }();
    if (s_chosen != ButtonStyle::Auto)
        return s_chosen;
    // Step 39b: follows the pad last used (an Xbox / XInput pad -> Xbox pictures; DualShock / DualSense and
    // anything else -> PlayStation pictures, as before).
    const ButtonStyle style = hid::g_inputDeviceController == hid::EInputDevice::Xbox ? ButtonStyle::Xbox : ButtonStyle::PlayStation;
    static std::atomic<int> s_last{-1};
    if (s_last.exchange(int(style)) != int(style))
        LOGFN("[input] button pictures (auto): {}", ButtonStyleText(style));
    return style;
}

const char* Config::ButtonStyleText(ButtonStyle style)
{
    return style == ButtonStyle::Xbox ? "xbox" : style == ButtonStyle::Odin ? "odin" : style == ButtonStyle::Auto ? "auto" : "playstation";
}

void Config::SetDisplayMode(const std::string& text)
{
    std::string s = text;
    for (auto& c : s) c = char(tolower(uint8_t(c)));
    if (s == "windowed" || s == "window") Display = DisplayMode::Windowed;
    else if (s == "borderless" || s == "borderless_fullscreen" || s == "fullscreen_desktop") Display = DisplayMode::Borderless;
    else if (s == "fullscreen" || s == "exclusive" || s == "exclusive_fullscreen") Display = DisplayMode::Fullscreen;
    else LOGFN_WARNING("Unknown display_mode '{}' (windowed / borderless / fullscreen)", text);
}

const char* Config::DisplayModeText(DisplayMode mode)
{
    return mode == DisplayMode::Windowed ? "windowed" : mode == DisplayMode::Borderless ? "borderless" : "fullscreen";
}

static void StoreCurrent()
{
    using namespace Config;
    Saved.resolution = Resolution;
    Saved.renderWidth = RenderWidth;
    Saved.renderHeight = RenderHeight;
    Saved.scaleX = ResolutionScaleX;
    Saved.scaleY = ResolutionScaleY;
    Saved.display = Display;
    Saved.fullscreenRefresh = FullscreenRefresh;
    Saved.vsync = VSync;
    Saved.fpsLimit = FpsLimit;
    Saved.antiAliasing = AntiAliasingMode;
    Saved.buttons = Buttons;
    Saved.pcStrings = PcStrings;
    Saved.vibration = Vibration;
}

// Step 25: the player's settings file is encoded (<exe>/user/config/settings.dat), so there is nothing
// readable to edit outside the game (the tester). Format: "TLRS" + 4-byte length + the settings text XOR-ed with
// a fixed pseudo-random stream. Test configs given with --config (.toml) stay plain text.
static bool IsEncoded(const std::filesystem::path& p) { return p.extension() == ".dat"; }

static void XorStream(std::string& data)
{
    uint32_t x = 0x9E3779B9u;
    for (auto& c : data)
    {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        c = char(uint8_t(c) ^ uint8_t(x >> 11));
    }
}

static bool ReadConfigText(const std::filesystem::path& path, std::string& text)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!IsEncoded(path))
    {
        text = std::move(data);
        return true;
    }
    if (data.size() < 8 || data.compare(0, 4, "TLRS") != 0)
        return false;
    uint32_t n = 0;
    memcpy(&n, data.data() + 4, 4);
    if (n > data.size() - 8)
        return false;
    text = data.substr(8, n);
    XorStream(text);
    return true;
}

static bool WriteConfigText(const std::filesystem::path& path, std::string text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    if (IsEncoded(path))
    {
        const uint32_t n = uint32_t(text.size());
        XorStream(text);
        out.write("TLRS", 4);
        out.write(reinterpret_cast<const char*>(&n), 4);
    }
    out.write(text.data(), std::streamsize(text.size()));
    return bool(out);
}

// Step 29: data location (Settings.exe). Stored in the registry so the game folder keeps only the
// exe files, ForgottenSands.pak and the UserData folder.
#ifdef _WIN32
static const wchar_t* RegKey()
{
    // FS_TEST_REG_KEY: tests use their own key so the player's choice never changes
    static const std::wstring key = [] { const wchar_t* t = _wgetenv(L"FS_TEST_REG_KEY"); return std::wstring(t && *t ? t : L"Software\\Forgotten Sands Recompiled"); }();
    return key.c_str();
}
static const wchar_t* kRegValue = L"DataLocation";

static std::filesystem::path KnownFolder(const KNOWNFOLDERID& id, const wchar_t* env)
{
    // the environment variable wins (tests point LOCALAPPDATA / TL_TEST_DOCUMENTS at a test folder)
    if (const wchar_t* e = _wgetenv(env); e && *e)
        return e;
    PWSTR p = nullptr;
    std::filesystem::path result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p)
        result = p;
    CoTaskMemFree(p);
    return result;
}
#endif

Config::DataLocation Config::GetDataLocation()
{
#ifdef _WIN32
    wchar_t text[32] = {};
    DWORD size = sizeof(text);
    if (RegGetValueW(HKEY_CURRENT_USER, RegKey(), kRegValue, RRF_RT_REG_SZ, nullptr, text, &size) == ERROR_SUCCESS)
    {
        if (wcscmp(text, L"documents") == 0) return DataLocation::Documents;
        if (wcscmp(text, L"appdata") == 0) return DataLocation::AppData;
    }
#endif
    return DataLocation::GameFolder;
}

const char* Config::DataLocationText(DataLocation location)
{
    return location == DataLocation::Documents ? "documents" : location == DataLocation::AppData ? "appdata" : "game";
}

bool Config::SetDataLocation(DataLocation location)
{
#ifdef _WIN32
    const std::string s = DataLocationText(location);
    const std::wstring w(s.begin(), s.end());
    return RegSetKeyValueW(HKEY_CURRENT_USER, RegKey(), kRegValue, REG_SZ, w.c_str(), DWORD((w.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
#else
    return false;
#endif
}

void Config::ClearDataLocation()
{
#ifdef _WIN32
    RegDeleteKeyValueW(HKEY_CURRENT_USER, RegKey(), kRegValue);
    RegDeleteKeyW(HKEY_CURRENT_USER, RegKey()); // only removed when empty
#endif
}

std::filesystem::path Config::DataFolder(const std::filesystem::path& exeRoot, DataLocation location)
{
#ifdef _WIN32
    if (location == DataLocation::Documents)
        if (auto docs = KnownFolder(FOLDERID_Documents, L"TL_TEST_DOCUMENTS"); !docs.empty())
            return docs / "My Games" / "Forgotten Sands Recompiled";
    if (location == DataLocation::AppData)
        if (auto local = KnownFolder(FOLDERID_LocalAppData, L"LOCALAPPDATA"); !local.empty())
            return local / "Forgotten Sands Recompiled";
#endif
    return exeRoot / "UserData";
}

int Config::MoveUserData(const std::filesystem::path& from, const std::filesystem::path& to, const std::filesystem::path& keep)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(from, ec))
        return -1;
    // lexically: fs::relative resolves the real path, which can differ (e.g. redirected AppData)
    auto files = [](const fs::path& root)
    {
        std::vector<fs::path> out;
        std::error_code e;
        for (auto it = fs::recursive_directory_iterator(root, e); !e && it != fs::recursive_directory_iterator(); it.increment(e))
            if (it->is_regular_file())
                if (fs::path rel = it->path().lexically_relative(root); !rel.empty() && *rel.begin() != "..")
                    out.push_back(rel);
        return out;
    };
    const auto sourceFiles = files(from);
    // 1. copy everything (the old folder stays complete until every copy worked)
    int moved = 0;
    for (const auto& rel : sourceFiles)
    {
        if (rel == keep)
            continue;
        fs::create_directories((to / rel).parent_path(), ec);
        if (!fs::copy_file(from / rel, to / rel, fs::copy_options::overwrite_existing, ec))
            return -1;
        moved++;
    }
    // 2. the new folder becomes an exact copy: older files there that the old folder does not have go
    std::set<fs::path> wanted(sourceFiles.begin(), sourceFiles.end());
    for (const auto& rel : files(to))
        if (rel != keep && !wanted.contains(rel))
            fs::remove(to / rel, ec);
    // 3. the old folder goes (no duplicates, the tester)
    for (const auto& rel : sourceFiles)
        fs::remove(from / rel, ec);
    std::vector<fs::path> dirs;
    for (auto it = fs::recursive_directory_iterator(from, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_directory())
            dirs.push_back(it->path());
    std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) { return a.native().size() > b.native().size(); });
    for (const auto& d : dirs)
        fs::remove(d, ec); // only removes empty folders
    fs::remove(from, ec);
    return moved;
}

// Step 26: release layout = <exe folder> with only the exe files and ForgottenSands.pak (the game data,
// packed). Step 29: saves, settings, caches and logs go to the chosen data location (default
// <exe>/UserData; earlier builds used %LOCALAPPDATA%\Forgotten Sands Recompiled, whose files are copied over
// on the first start). Development builds without a pak keep <exe>/user.
static std::filesystem::path DefaultUserRoot(const std::filesystem::path& exeRoot)
{
    std::error_code ec;
    if (!std::filesystem::exists(exeRoot / "ForgottenSands.pak", ec))
        return exeRoot / "user";

    using Config::DataLocation;
    DataLocation location = Config::GetDataLocation();
    std::filesystem::path root = Config::DataFolder(exeRoot, location);
    std::filesystem::create_directories(root / "config", ec);
    if (ec && location == DataLocation::GameFolder)
    {
        // game folder not writable (e.g. under Program Files): use AppData instead
        location = DataLocation::AppData;
        root = Config::DataFolder(exeRoot, location);
        std::filesystem::create_directories(root / "config", ec);
    }
    // Step 30: no automatic copy from older data folders any more (the tester: deleting UserData must give a
    // fresh start). Settings.exe still copies the files when the save location is changed.
    return root;
}

void Config::Load(const std::filesystem::path& exeRoot, const std::filesystem::path& configOverride)
{
    // Step 24/25: the settings live in <user>/config/settings.dat (encoded; the tester: no settings file to
    // edit outside the game). An older plain settings file is converted (its values are kept).
    std::error_code ec;
    const std::filesystem::path userRoot = DefaultUserRoot(exeRoot);
    // (a new install without the older encoded file gets the plain one: deleting settings.toml restores the defaults)
    if (configOverride.empty() && (std::filesystem::exists(exeRoot / "settings.toml", ec) || !std::filesystem::exists(userRoot / "config" / "settings.dat", ec)))
    {
        // Step 36 (public release): a plain settings file next to the exe wins (made with the defaults if missing,
        // see below: the release zip ships one).
        ConfigPath = exeRoot / "settings.toml";
    }
    else if (configOverride.empty())
    {
        ConfigPath = userRoot / "config" / "settings.dat";
        std::filesystem::create_directories(ConfigPath.parent_path(), ec);
        for (const auto& old : { exeRoot / "user" / "config" / "settings.toml", exeRoot / "ForgottenSandsRecomp.toml" })
        {
            std::string text;
            if (!std::filesystem::exists(ConfigPath, ec) && std::filesystem::exists(old, ec) && ReadConfigText(old, text) && WriteConfigText(ConfigPath, text))
                LOGFN("[config] settings converted from {}", (const char*)old.u8string().c_str());
        }
    }
    else
    {
        ConfigPath = configOverride;
    }
    const auto& configPath = ConfigPath;

    if (!std::filesystem::exists(configPath, ec))
        WriteConfigText(configPath, DefaultConfigText);

    std::string gamePath, xexPath, userPath;
    bool legacyButtons = false;

    try
    {
        std::string text;
        if (!ReadConfigText(configPath, text))
            text = DefaultConfigText; // unreadable: start from the defaults (the file is rewritten on the next save)
        auto tbl = toml::parse(text);
        gamePath = tbl["game_path"].value_or(std::string());
        xexPath = tbl["xex_path"].value_or(std::string());
        userPath = tbl["user_path"].value_or(std::string());
        Language = tbl["language"].value_or(int64_t(1));
        TraceImports = tbl["trace_imports"].value_or(true);
        LogFileAccess = tbl["log_file_access"].value_or(true);
        Verbose = tbl["verbose"].value_or(false);
        Window = tbl["window"].value_or(true);
        MasterVolume = float(tbl["master_volume"].value_or(1.0));
        Surround = tbl["surround"].value_or(false);
        Vibration = tbl["vibration"].value_or(true);
        ResetAchievements = tbl["reset_achievements"].value_or(false);
        VSync = tbl["vsync"].value_or(true);
        AllowBackgroundInput = tbl["background_input"].value_or(false);
        KeyboardMouse = tbl["keyboard_mouse"].value_or(false);
        FpsLimit = int32_t(tbl["fps_limit"].value_or(int64_t(FpsLimit)));
        PlayerName = tbl["player_name"].value_or(std::string());
        PetName = tbl["pet_name"].value_or(std::string());
        AudioDump = tbl["audio_dump"].value_or(std::string());

        ResolutionScaleX = float(tbl["resolution_scale_x"].value_or(1.5));
        ResolutionScaleY = float(tbl["resolution_scale_y"].value_or(1.5));
        ResolutionScaleX = std::clamp(ResolutionScaleX, 0.5f, 4.0f);
        ResolutionScaleY = std::clamp(ResolutionScaleY, 0.5f, 4.0f);
        if (auto res = tbl["resolution"].value<std::string>())
            SetResolution(*res);
        auto w = tbl["width"].value<int64_t>();
        auto h = tbl["height"].value<int64_t>();
        if (w && h && *w >= 320 && *h >= 180)
        {
            Resolution = ResolutionMode::Fixed;
            RenderWidth = uint32_t(*w);
            RenderHeight = uint32_t(*h);
        }
        // display_mode (Step 8); older files only have fullscreen = true/false (borderless).
        if (auto dm = tbl["display_mode"].value<std::string>())
            SetDisplayMode(*dm);
        else
            Display = tbl["fullscreen"].value_or(true) ? DisplayMode::Borderless : DisplayMode::Windowed; // Step 28: borderless by default
        FullscreenRefresh = uint32_t(std::max<int64_t>(0, tbl["fullscreen_refresh"].value_or(int64_t(0))));
        WindowWidth = uint32_t(std::max<int64_t>(0, tbl["window_width"].value_or(int64_t(0))));
        WindowHeight = uint32_t(std::max<int64_t>(0, tbl["window_height"].value_or(int64_t(0))));
        if (auto aa = tbl["antialiasing"].value<std::string>())
            SetAntiAliasing(*aa);
        // Step 14: always PlayStation button pictures and PC wording (no Xbox options any more; the toml
        // keys are ignored, --buttons / --xbox-strings on the command line still work for tests)
#ifdef __ANDROID__
        // Step 37: on Android the pictures follow button_style (default "odin": the letters on the device's buttons)
        if (auto style = tbl["button_style"].value<std::string>())
            SetButtonStyle(*style);
#else
        // Step 39b (GitHub PC #1): the PC follows button_style too. Files from 1.0-1.2 say "playstation" under the
        // comment "always PlayStation buttons" (the key did nothing then): those become "auto" (file updated below).
        legacyButtons = text.find("# button_style / pc_strings: always PlayStation buttons") != std::string::npos;
        if (legacyButtons)
            Buttons = ButtonStyle::Auto;
        else if (auto style = tbl["button_style"].value<std::string>())
            SetButtonStyle(*style);
#endif
        PcStrings = true;
    }
    catch (const std::exception& e)
    {
        LOGFN_ERROR("Failed to parse {}: {}", (const char*)configPath.u8string().c_str(), e.what());
    }

    StoreCurrent();

    if (legacyButtons)
    {
        // Step 39b: the old comment + "playstation" -> the new comment + "auto" (every other line stays as it is).
        std::string text;
        if (ReadConfigText(configPath, text))
        {
            const std::string oldComment = "# button_style / pc_strings: always PlayStation buttons and PC wording (kept for older files)";
            const char* newComment[] = {
                "# button_style: pictures of the buttons in the game's texts: \"auto\" (Xbox buttons with an Xbox controller,",
                "# PlayStation buttons with a DualShock / DualSense or other controller), \"xbox\" or \"playstation\".",
                "# pc_strings: PC wording." };
            const std::regex keyLine("^\\s*button_style\\s*=.*$");
            std::istringstream in(text);
            std::string line, out;
            while (std::getline(in, line))
            {
                const bool cr = !line.empty() && line.back() == '\r';
                if (cr) line.pop_back();
                const char* eol = cr ? "\r\n" : "\n";
                if (line == oldComment)
                {
                    for (const char* c : newComment) out += std::string(c) + eol;
                    continue;
                }
                if (std::regex_match(line, keyLine)) line = "button_style = \"auto\"";
                out += line + eol;
            }
            if (WriteConfigText(configPath, out))
                LOGFN("[config] button_style set to \"auto\" (Xbox pictures with an Xbox controller)");
        }
    }

    auto u8path = [](const std::string& s) { return std::filesystem::path(std::u8string_view((const char8_t*)s.c_str())); };

    if (!gamePath.empty())
        GamePath = u8path(gamePath);
    else if (std::filesystem::exists(exeRoot / "ForgottenSands.pak", ec))
        GamePath = exeRoot / "ForgottenSands.pak"; // Step 26: the packed game (FileSystem mounts it)
    else
        GamePath = exeRoot / "game"; // Step 36: the game folder next to the exe (unpacked from the player's disc image)

    XexPath = xexPath.empty() ? GamePath / "default.xex" : u8path(xexPath);
    UserPath = userPath.empty() ? userRoot : u8path(userPath);
    // FS_USER=<folder>: Claude's test runs keep their saves/settings apart from the tester's.
    if (const char* u = getenv("FS_USER"); u && *u)
        UserPath = u8path(u);

    std::filesystem::create_directories(UserPath, ec);
}

static std::string FloatText(float v)
{
    std::string s = fmt::format("{:.3f}", v);
    while (s.size() > 3 && s.back() == '0' && s[s.size() - 2] != '.') s.pop_back();
    return s;
}

bool Config::Save()
{
    const Stored& s = Saved;
    const std::pair<std::string, std::string> values[] =
    {
        { "resolution", "\"" + ResolutionText(s.resolution, s.renderWidth, s.renderHeight) + "\"" },
        { "resolution_scale_x", FloatText(s.scaleX) },
        { "resolution_scale_y", FloatText(s.scaleY) },
        { "display_mode", std::string("\"") + DisplayModeText(s.display) + "\"" },
        { "fullscreen", s.display != DisplayMode::Windowed ? "true" : "false" },
        { "fullscreen_refresh", std::to_string(s.fullscreenRefresh) },
        { "vsync", s.vsync ? "true" : "false" },
        { "fps_limit", std::to_string(s.fpsLimit) },
        { "antialiasing", std::string("\"") + AntiAliasingText(s.antiAliasing) + "\"" },
        { "button_style", std::string("\"") + ButtonStyleText(s.buttons) + "\"" },
        { "pc_strings", s.pcStrings ? "true" : "false" },
        { "vibration", s.vibration ? "true" : "false" },
    };

    std::vector<std::string> lines;
    {
        std::string text;
        if (!ReadConfigText(ConfigPath, text))
            text = DefaultConfigText;
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            lines.push_back(line);
        }
    }

    bool appendedHeader = false;
    for (const auto& [key, value] : values)
    {
        const std::regex keyLine("^\\s*" + key + "\\s*=.*$");
        bool found = false;
        for (auto& line : lines)
        {
            if (std::regex_match(line, keyLine))
            {
                line = key + " = " + value;
                found = true;
            }
        }
        if (!found)
        {
            if (!appendedHeader)
            {
                lines.push_back("");
                lines.push_back("# --- Saved by the in-game PC settings menu (Options -> PC Settings) ---");
                appendedHeader = true;
            }
            lines.push_back(key + " = " + value);
        }
    }

    // Write a temporary file first, then replace the old one (no half-written config on a crash).
    // (the temporary name keeps the extension, so an encoded file is written encoded)
    const auto tmp = std::filesystem::path(ConfigPath).replace_extension(".tmp" + ConfigPath.extension().string());
    {
        std::string text;
        for (auto& line : lines)
            text += line + "\n";
        if (!WriteConfigText(tmp, text))
        {
            LOGFN_ERROR("Could not write {}", (const char*)tmp.u8string().c_str());
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, ConfigPath, ec);
    if (ec)
    {
        LOGFN_ERROR("Could not replace {}: {}", (const char*)ConfigPath.u8string().c_str(), ec.message());
        return false;
    }
    LOGFN("[config] saved {}", (const char*)ConfigPath.u8string().c_str());
    return true;
}

bool Config::SetSettingLine(const std::string& key, const std::string& value)
{
    std::string text;
    if (!ReadConfigText(ConfigPath, text))
        return false;
    const std::regex keyLine("^\\s*" + key + "\\s*=.*$");
    std::istringstream in(text);
    std::string line, out;
    bool found = false;
    while (std::getline(in, line))
    {
        const bool cr = !line.empty() && line.back() == '\r';
        if (cr) line.pop_back();
        if (std::regex_match(line, keyLine)) { line = key + " = " + value; found = true; }
        out += line + (cr ? "\r\n" : "\n");
    }
    if (!found)
        return false;
    const auto tmp = std::filesystem::path(ConfigPath).replace_extension(".tmp" + ConfigPath.extension().string());
    if (!WriteConfigText(tmp, out))
        return false;
    std::error_code ec;
    std::filesystem::rename(tmp, ConfigPath, ec);
    return !ec;
}

bool Config::WriteDefaultSettings(const std::filesystem::path& file)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << DefaultConfigText;
    return bool(out);
}
