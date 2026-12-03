#include <stdafx.h>
#include <os/logger.h>

// Step 40 (GitHub Android #6, "No Upgrade Points Accumulating"): hand-written versions of guest functions that
// XenonRecomp translated wrongly. In each case a function shares code with a piece that the recompiler made into a
// separate function, and the branch into that shared code was dropped (the generated C++ has "// ERROR <address>"
// there and just returns). Each version below does exactly what the PowerPC code does.

// ---------------------------------------------------------------------------------------------------------------
// sub_8229B568(player r3, upgrade slot r4) -> r3 = the level bought in that upgrade slot (0..3), 4 = not bought.
// It jumps through a byte table to one small piece per slot. Slots that are a yes/no upgrade (a power, a bonus)
// load one byte of the player object and then all branch to a shared tail at 0x8229B594:
//     addic r11,r11,-1 / li r10,4 / subfe r11,r11,r11 / and r3,r11,r10 / blr      -> r3 = byte ? 0 : 4
// The recompiler gave each piece its own function (sub_8229B5A8 ... sub_8229B5F8), but the "b 0x8229B594" into
// the middle of sub_8229B590 was lost, so 11 of the slots returned with r3 still holding the player pointer.
// The upgrade menu counts spent points as the sum of (level + 1) over all slots (sub_8228B8F8), so those 11 slots
// counted as hundreds of millions of spent points: available = levels earned - spent was always shown as 0, and
// the game said "new upgrade points" while none could be spent. Same bug on PC and Android (shared code).
static inline void UpgradeSlotBoughtTail(PPCContext& __restrict ctx, uint32_t byteOffset, uint8_t* base)
{
    const uint8_t bought = PPC_LOAD_U8(ctx.r3.u32 + byteOffset);
    // r11 = bought ? 0 : 0xFFFFFFFF (subfe of itself with the carry of "byte - 1"), r10 = 4, r3 = r11 & r10
    ctx.r11.u64 = bought ? 0 : 0xFFFFFFFFFFFFFFFFull;
    ctx.r10.s64 = 4;
    ctx.r3.u64 = ctx.r11.u64 & ctx.r10.u64;
}

#define FS_UPGRADE_SLOT_PIECE(addr, offset) \
    PPC_FUNC(sub_##addr) { UpgradeSlotBoughtTail(ctx, offset, base); }

FS_UPGRADE_SLOT_PIECE(8229B5A8, 663)
FS_UPGRADE_SLOT_PIECE(8229B5B0, 660)
FS_UPGRADE_SLOT_PIECE(8229B5B8, 664)
FS_UPGRADE_SLOT_PIECE(8229B5C0, 673)
FS_UPGRADE_SLOT_PIECE(8229B5C8, 674)
FS_UPGRADE_SLOT_PIECE(8229B5D0, 667)
FS_UPGRADE_SLOT_PIECE(8229B5D8, 672)
FS_UPGRADE_SLOT_PIECE(8229B5E0, 668)
FS_UPGRADE_SLOT_PIECE(8229B5E8, 671)
FS_UPGRADE_SLOT_PIECE(8229B5F0, 666)
FS_UPGRADE_SLOT_PIECE(8229B5F8, 670)

#undef FS_UPGRADE_SLOT_PIECE

// Test switch FS_TEST_XP=<amount>: the first time the upgrade menu fills in its numbers (sub_822808A0, on the game's
// own thread), the player first gets <amount> XP through the game's own "add XP" function sub_8228B968(xp object,
// amount) - the one kills call (callers 0x822821B8 / 0x824F8E28); it levels up and grants points as usual. The XP
// object is the global at 0x82F68C6C (fields: +36 XP into the current level, +40 level, +44 bonus points).
// Used to check the fix without fighting first. Never set in normal play.
PPC_FUNC_IMPL(__imp__sub_822808A0);
PPC_FUNC(sub_822808A0)
{
    static const uint32_t s_testXp = [] { const char* e = getenv("FS_TEST_XP"); return e ? uint32_t(strtoul(e, nullptr, 10)) : 0u; }();
    static std::atomic<bool> s_done{false};
    if (s_testXp != 0 && !s_done.exchange(true))
    {
        const uint32_t xpObject = PPC_LOAD_U32(0x82F68C6C);
        if (xpObject != 0)
        {
            const uint32_t before = PPC_LOAD_U32(xpObject + 40);
            const auto r3 = ctx.r3, r4 = ctx.r4;
            ctx.r3.u64 = xpObject;
            ctx.r4.u64 = s_testXp;
            sub_8228B968(ctx, base);
            ctx.r3 = r3;
            ctx.r4 = r4;
            LOGFN("[test] FS_TEST_XP: +{} XP, level {} -> {}, XP now {}", s_testXp, before, PPC_LOAD_U32(xpObject + 40), PPC_LOAD_U32(xpObject + 36));
        }
        // FS_TEST_MENU_ENABLED=1: also allow buying before the story enables it. The menu is greyed out (Flash
        // "menuEnableState") until byte 864 or byte 661 of the player's upgrade object (global 0x82F68C80) is set;
        // the game's script command sub_82301C30 sets byte 864. Early saves (before that) can then test buying.
        const uint32_t upgrades = PPC_LOAD_U32(0x82F68C80);
        if (upgrades != 0 && getenv("FS_TEST_MENU_ENABLED") != nullptr)
        {
            PPC_STORE_U8(upgrades + 864, 1);
            LOGN("[test] FS_TEST_MENU_ENABLED: upgrade menu enabled");
        }
    }
    __imp__sub_822808A0(ctx, base);
}

// Test switch FS_LOG_UPGRADE_MENU=1: logs the commands the upgrade menu's Flash UI sends to the game
// (sub_82280C58 compares the command name with sub_8265C7B0 against UTF-16 names such as ActivatePower,
// ConfirmUpgrades, ShowMissingPointsError).
static thread_local bool t_inUpgradeMenuCommand = false;
static const bool s_logUpgradeMenu = getenv("FS_LOG_UPGRADE_MENU") != nullptr;

PPC_FUNC_IMPL(__imp__sub_82280C58);
PPC_FUNC(sub_82280C58)
{
    if (!s_logUpgradeMenu)
    {
        __imp__sub_82280C58(ctx, base);
        return;
    }
    t_inUpgradeMenuCommand = true;
    __imp__sub_82280C58(ctx, base);
    t_inUpgradeMenuCommand = false;
    const uint32_t xpObject = PPC_LOAD_U32(0x82F68C6C);
    if (xpObject != 0)
    {
        const auto r3 = ctx.r3;
        sub_8228B8F8(ctx, base); // points spent (sum over the upgrade slots)
        const uint32_t spent = ctx.r3.u32;
        ctx.r3 = r3;
        LOGFN("[upgrade menu] after command: level {} (+{} bonus), XP {}, points spent {}", PPC_LOAD_U32(xpObject + 40),
            PPC_LOAD_U32(xpObject + 44), PPC_LOAD_U32(xpObject + 36), spent);
    }
}

PPC_FUNC_IMPL(__imp__sub_8265C7B0);
PPC_FUNC(sub_8265C7B0)
{
    const uint32_t literal = ctx.r4.u32;
    __imp__sub_8265C7B0(ctx, base);
    if (s_logUpgradeMenu && t_inUpgradeMenuCommand && (ctx.r3.u32 & 0xFF) != 0 && literal != 0)
    {
        std::string name;
        for (uint32_t i = 0; i < 64; i++)
        {
            const uint16_t c = PPC_LOAD_U16(literal + i * 2);
            if (c == 0) break;
            name += char(c < 128 ? c : '?');
        }
        LOGFN("[upgrade menu] Flash command: {}", name);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// sub_82CC1EA8(r3, status r4, record r5) -> r3: maps a status 0..3 to fields of a record (callers 0x82CC2368 and
// 0x82CC24CC, after a virtual read/write call). Found by the same check (the other "// ERROR" in the generated code).
// The translation returned without setting r3 for status > 3 (should be 0) and did nothing for status 3 (the
// PowerPC code falls through into the status 2 piece at 0x82CC1EC4, which the recompiler made a separate function).
PPC_FUNC(sub_82CC1EA8)
{
    const uint32_t status = ctx.r4.u32;
    const uint32_t rec = ctx.r5.u32;
    switch (status)
    {
    case 0: // 0x82CC1EF4
        ctx.r11.s64 = 0;
        ctx.r10.s64 = 2;
        PPC_STORE_U32(rec + 12, 0);
        ctx.r3.s64 = 1;
        PPC_STORE_U8(rec + 20, 2);
        PPC_STORE_U8(rec + 21, 0);
        break;
    case 1: // 0x82CC1ED4, falls into 0x82CC1EEC
        ctx.r11.s64 = -1;
        ctx.r10.s64 = 2;
        ctx.r9.s64 = 0;
        PPC_STORE_U32(rec + 12, 0xFFFFFFFFu);
        PPC_STORE_U8(rec + 20, 2);
        PPC_STORE_U8(rec + 21, 0);
        ctx.r3.s64 = 0;
        break;
    case 2: // 0x82CC1EC4
    case 3: // second bdz not taken: falls through to 0x82CC1EC4
        ctx.r11.s64 = 1;
        ctx.r3.s64 = 1;
        PPC_STORE_U8(rec + 20, 1);
        break;
    default: // 0x82CC1EEC
    {
        static std::atomic<uint32_t> s_count{0};
        if (s_count++ < 3)
            LOGFN("[recomp fix] sub_82CC1EA8 status {} -> 0", status);
        ctx.r3.s64 = 0;
        break;
    }
    }
}
