// HyperOS 4 (Flutter/Rust) launcher layout & typography module for REDMI K Pad 2.
// Loaded via Zygisk Next + HyperOS Runtime API v1 inside com.miui.home.
//
// Applies:
//   - Landscape 6x5 aligned to iPadOS 26 (cellw 127.0, cellpad 143.27, cellh 90.0,
//     iconsize 60.0, cellshift +17.0, dockicon 60.5, dockh 95.5, dockradius 12.0,
//     dockgap 0.58, dockbottom 6.5, dockrecent 3, lindh 47.5 dp, indspace 2.0 dp, dotsize 16.0 dp)
//   - Portrait 5x6 aligned to iPadOS 26 (pcellw 95.5, pcellpad 88.92, pcellh 126.0,
//     piconsize 60.0, ptoppad 86.0, pdockicon 58.0, pdockh 78.0, pdockgap 0.48,
//     pdockbottom 4.5, pdockhmargin 15.0, pdockminh 72.0, pindh 144.0 dp, pdockrecent 3; 4x6 via pcols=4)
//   - Icon size: home app icons are sized by the snapshot ShortcutConfigManager
//     takes in initConfig (launcherIconWidth/Height), the icon decoder reads
//     the live IconConfig.iconSize, so the icon size is spliced at the
//     initConfig read and written to both (6 columns -> landscape iconsize,
//     4 columns -> portrait piconsize), with GridConfig.dockHeightPx synced.
//     Dock icon reads via HotSeatsConstants2._dockGridConfig are decoupled to
//     dockicon / pdockicon. debug.kpad.iconsnap=0 disables snapshot splice.
//   - Label typography (10.0 dp, w600 Semibold, fontFamily=MiSans)
//   - Disables GridOccupancyController.onOrientationChanged DB reflow when rows>=5
//     so 6x5 <-> 4x6 rotation never corrupts launcher_rotatable6x5.db.
//   - Hides the system gesture indicator (home handle) on the Home Screen
//     via EXTRA_FLAG_HIDE_NAV_BAR_VISUAL (0x2000) in LayoutParams::write_to_parcel
//     (debug.kpad.hidegesture=1, set 0 to disable).

#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "dart_scanner.hpp"
#include "split_layout.hpp"
#include "zygisk_next_api.h"

#define LOG_TAG "KPAD_HYOS"

#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
#ifndef KPAD_DEFAULT_ENGINE_PATH
#define KPAD_DEFAULT_ENGINE_PATH ""
#endif

namespace {

int g_crashlog_en = 0;
int g_logfd = -1;

void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_write(ANDROID_LOG_INFO, LOG_TAG, buf);
    if (g_crashlog_en) {
        __android_log_buf_write(LOG_ID_CRASH, ANDROID_LOG_INFO, LOG_TAG, buf);
    }
}

void flog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void flog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (g_logfd >= 0) write(g_logfd, buf, static_cast<size_t>(n));
}

void open_log_fd() {
    if (g_logfd >= 0) return;
    g_logfd = open("/data/user_de/0/com.miui.home/kpad_hyos.log",
                   O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (g_logfd < 0) {
        mkdir("/data/user/0/com.miui.home/files", 0700);
        g_logfd = open("/data/user/0/com.miui.home/files/kpad_hyos.log",
                       O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (g_logfd < 0) return;
    }
    flog("===== launcher pid=%d =====\n", getpid());
}

ZygiskNextAPI g_api{};

// ---------------------------------------------------------------------------
// Page-clone patching & Dart AOT trampoline helpers.
// ---------------------------------------------------------------------------
constexpr uint32_t kNop = 0xD503201Fu;
constexpr uint32_t kDartPrologueWord = 0xa9bf79fdu;

uintptr_t g_cloned_pages[128] = {};
int g_cloned_count = 0;

void sync_icache(void *start, size_t len) {
    __builtin___clear_cache(reinterpret_cast<char *>(start),
                            reinterpret_cast<char *>(start) + len);
}

bool words_relocatable(const uint32_t *w, int count) {
    for (int i = 0; i < count; ++i) {
        const uint32_t insn = w[i];
        if ((insn & 0x1F000000u) == 0x10000000u) return false; // adr / adrp
        if ((insn & 0x7C000000u) == 0x14000000u) return false; // b / bl
        if ((insn & 0xFF000010u) == 0x54000000u) return false; // b.cond
        if ((insn & 0x7E000000u) == 0x34000000u) return false; // cbz / cbnz
        if ((insn & 0x7E000000u) == 0x36000000u) return false; // tbz / tbnz
        if ((insn & 0x3B000000u) == 0x18000000u) return false; // ldr literal
    }
    return true;
}

int reloc_block(const uint32_t *src, uintptr_t src_pc, uint32_t *out) {
    int n = 0;
    for (int i = 0; i < 4; ++i) {
        const uint32_t in = src[i];
        const uintptr_t spc = src_pc + static_cast<uintptr_t>(i) * 4;
        if ((in & 0x9F000000u) == 0x90000000u) { // adrp
            const uint32_t rd = in & 31;
            int64_t imm = static_cast<int64_t>(((in >> 5) & 0x7FFFF) << 2 | ((in >> 29) & 3));
            if (imm & (1 << 20)) imm -= (1 << 21);
            const uint64_t target_page = (spc & ~0xFFFULL) + (static_cast<uint64_t>(imm) << 12);
            if (n & 1) out[n++] = kNop;
            out[n++] = 0x58000040u | rd; // ldr x<rd>, #8
            out[n++] = 0x14000003u;      // b .+12
            out[n++] = static_cast<uint32_t>(target_page & 0xFFFFFFFFu);
            out[n++] = static_cast<uint32_t>(target_page >> 32);
            continue;
        }
        if (!words_relocatable(&in, 1)) return -1;
        out[n++] = in;
    }
    return n;
}

bool clone_page_write(uintptr_t addr, const void *src, size_t len) {
    const uintptr_t page = addr & ~0xFFFULL;
    if (addr + len > page + 0x1000) return false;
    for (int i = 0; i < g_cloned_count; ++i) {
        if (g_cloned_pages[i] == page) {
            memcpy(reinterpret_cast<void *>(addr), src, len);
            sync_icache(reinterpret_cast<void *>(addr), len);
            return true;
        }
    }
    uint8_t buf[0x1000];
    memcpy(buf, reinterpret_cast<const void *>(page), sizeof(buf));
    memcpy(buf + (addr - page), src, len);
    void *scratch = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (scratch == MAP_FAILED) {
        logf("clone_page: scratch mmap failed errno=%d", errno);
        return false;
    }
    memcpy(scratch, buf, sizeof(buf));
    void *moved = mremap(scratch, 0x1000, 0x1000, MREMAP_MAYMOVE | MREMAP_FIXED,
                         reinterpret_cast<void *>(page));
    if (moved == MAP_FAILED) {
        logf("clone_page: mremap failed errno=%d page=%p", errno, reinterpret_cast<void *>(page));
        munmap(scratch, 0x1000);
        return false;
    }
    sync_icache(reinterpret_cast<void *>(page), 0x1000);
    if (g_cloned_count < 128) g_cloned_pages[g_cloned_count++] = page;
    return true;
}

uintptr_t g_dart_island_next = 0;
uintptr_t g_dart_island_end = 0;

bool ensure_dart_island() {
    if (g_dart_island_next) return true;
    void *anon = mmap(nullptr, 64 * 1024, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (anon == MAP_FAILED) {
        logf("dart island: mmap failed errno=%d", errno);
        return false;
    }
    g_dart_island_next = reinterpret_cast<uintptr_t>(anon);
    g_dart_island_end = g_dart_island_next + 64 * 1024;
    return true;
}

bool dart_clone_hook(void *target, void *replacement, void **original, const char *tag) {
    if (!g_dart_island_next || g_dart_island_next + 128 > g_dart_island_end) {
        logf("dart_hook %s: no island", tag);
        return false;
    }
    uint8_t *island = reinterpret_cast<uint8_t *>(g_dart_island_next);
    uint32_t words[32] = {};
    int n = reloc_block(static_cast<const uint32_t *>(target),
                        reinterpret_cast<uintptr_t>(target), words);
    if (n < 0) {
        logf("dart_hook %s: prologue not relocatable", tag);
        return false;
    }
    if (n & 1) words[n++] = kNop;
    words[n++] = 0x58000050u; // ldr x16, #8
    words[n++] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(&words[n]) = reinterpret_cast<uint64_t>(target) + 16;
    n += 2;
    const size_t bytes = static_cast<size_t>(n) * 4;
    memcpy(island, words, bytes);
    sync_icache(island, bytes);
    g_dart_island_next += (bytes + 15) & ~size_t(15);

    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(replacement);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(target), patch, sizeof(patch))) {
        logf("dart_hook %s: target write failed", tag);
        return false;
    }
    *original = island;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Assembly-visible state & trampolines (hidden visibility for adrp/:lo12:).
// ---------------------------------------------------------------------------
extern "C" {
__attribute__((visibility("hidden"))) void *g_build_children_orig = nullptr;
__attribute__((visibility("hidden"))) void *g_load_data_orig = nullptr;

// Landscape 6x5 geometry
__attribute__((visibility("hidden"))) int g_cfg_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_cfg_bits = 0;
__attribute__((visibility("hidden"))) uint64_t g_cfg_pad_bits = 0;
__attribute__((visibility("hidden"))) int g_cfg_pad_en = 0;
__attribute__((visibility("hidden"))) int g_rows_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_rows_val = 5;
__attribute__((visibility("hidden"))) uint64_t g_p_cols_val = 5;
__attribute__((visibility("hidden"))) int g_cellh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_cellh_bits = 0;
__attribute__((visibility("hidden"))) int g_icon_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_icon_bits = 0;
__attribute__((visibility("hidden"))) int g_icontop_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_icontop_bits = 0;
__attribute__((visibility("hidden"))) int g_dockh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_dockh_bits = 0;
__attribute__((visibility("hidden"))) int g_p_dockh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dockh_bits = 0;

// Portrait indicator / Dock extras (v1.3.0)
__attribute__((visibility("hidden"))) int g_cur_is_portrait = 0;
__attribute__((visibility("hidden"))) int g_l_indh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_l_indh_bits = 0;
__attribute__((visibility("hidden"))) int g_l_dockh_splice_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_l_dockh_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_l_dockh_hits = 0;
__attribute__((visibility("hidden"))) int g_dock_bottom_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_dock_bottom_bits = 0;
__attribute__((visibility("hidden"))) int g_p_dock_bottom_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dock_bottom_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_screen_mb_hits = 0;
__attribute__((visibility("hidden"))) int g_p_indh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_indh_bits = 0;
__attribute__((visibility("hidden"))) int g_p_dockh_splice_en = 0;
__attribute__((visibility("hidden"))) uintptr_t g_p_dockh_resume = 0;
__attribute__((visibility("hidden"))) uint32_t g_p_dockh_pool_off = 0;
__attribute__((visibility("hidden"))) unsigned long long g_p_dockh_hits = 0;
__attribute__((visibility("hidden"))) int g_p_dock_hmargin_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dock_hmargin_bits = 0;
__attribute__((visibility("hidden"))) uintptr_t g_calc_hmargin_resume = 0;
__attribute__((visibility("hidden"))) uint32_t g_calc_hmargin_pool_off = 0;
__attribute__((visibility("hidden"))) unsigned long long g_p_dock_hmargin_hits = 0;
__attribute__((visibility("hidden"))) int g_calc_is_port = 0;
__attribute__((visibility("hidden"))) uint64_t g_port_minw_bits = 0x4079000000000000ULL; // 400.0
__attribute__((visibility("hidden"))) uint64_t g_port_maxw_bits = 0x4087700000000000ULL; // 750.0
__attribute__((visibility("hidden"))) int g_p_dock_minh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dock_minh_bits = 0;
__attribute__((visibility("hidden"))) uintptr_t g_calc_minh_resume = 0;
__attribute__((visibility("hidden"))) unsigned long long g_p_dock_minh_hits = 0;

__attribute__((visibility("hidden"))) int g_dockicon_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_dockicon_bits = 0;
__attribute__((visibility("hidden"))) int g_p_dockicon_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dockicon_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockicon_sites = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockicon_hits = 0;
__attribute__((visibility("hidden"))) int g_dockgap_en = 1;
__attribute__((visibility("hidden"))) uint64_t g_dockgap_bits = 0;
__attribute__((visibility("hidden"))) int g_pdockgap_en = 1;
__attribute__((visibility("hidden"))) uint64_t g_pdockgap_bits = 0;
__attribute__((visibility("hidden"))) uint64_t g_dockgap_stock_bits = 0x3fd6822c0a3d70a4ULL;
__attribute__((visibility("hidden"))) unsigned long long g_dockgap_patches = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockgap_hits = 0;
__attribute__((visibility("hidden"))) int g_dockh_scale_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_dockh_scale_bits = 0;
__attribute__((visibility("hidden"))) int g_p_dockh_scale_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dockh_scale_bits = 0;
__attribute__((visibility("hidden"))) uint32_t g_dockh_scale_pool_off = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockh_scale_patches = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockh_scale_hits = 0;
__attribute__((visibility("hidden"))) int g_dockrecent_val = 3;
__attribute__((visibility("hidden"))) int g_pdockrecent_val = 3;
__attribute__((visibility("hidden"))) unsigned long long g_dockrecent_patches = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockrecent_hits = 0;
__attribute__((visibility("hidden"))) int g_dockallapps_en = 1;
__attribute__((visibility("hidden"))) int g_nodrawerswipe_en = 1;
int g_norelay_en = 1;
unsigned long long g_norelay_patches = 0;
__attribute__((visibility("hidden"))) uintptr_t g_allapps_factory_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_home_factory_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_goto_state_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_is_registered_addr = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_lsm_off = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_state_normal_off = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_state_allapps_off = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockallapps_patches = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockallapps_hits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_allapps_tap_hits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_nodrawerswipe_patches = 0;
__attribute__((visibility("hidden"))) unsigned long long g_cfg_patches = 0;

// 80.0 dp: admits both stock 6x5 (~100.03 dp), 6x4 (~125.04 dp), and 4x6 (~125.04 dp),
// while rejecting narrow folder/sub-grid configs.
__attribute__((visibility("hidden"))) uint64_t g_cfg_min_bits = 0x4054000000000000ULL;

// Portrait 4x6 geometry
__attribute__((visibility("hidden"))) int g_p_cellw_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_cellw_bits = 0;
__attribute__((visibility("hidden"))) int g_p_cellh_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_cellh_bits = 0;
__attribute__((visibility("hidden"))) int g_p_pad_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_pad_bits = 0;
__attribute__((visibility("hidden"))) int g_p_icon_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_icon_bits = 0;
__attribute__((visibility("hidden"))) int g_p_icontop_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_icontop_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_p_patches = 0;

// Icon size snapshot splice state (ShortcutConfigManager.initConfig)
__attribute__((visibility("hidden"))) int g_snap_en = 0;
__attribute__((visibility("hidden"))) int g_snap_live_en = 1;
__attribute__((visibility("hidden"))) uintptr_t g_snap_resume = 0;
__attribute__((visibility("hidden"))) unsigned long long g_snap_hits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_snap_applied = 0;
__attribute__((visibility("hidden"))) double g_snap_last = 0;

// Top padding splice state
__attribute__((visibility("hidden"))) int g_toppad_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_toppad_bits = 0;
__attribute__((visibility("hidden"))) uintptr_t g_toppad_resume = 0;
__attribute__((visibility("hidden"))) unsigned long long g_toppad_hits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_toppad_applied = 0;
__attribute__((visibility("hidden"))) double g_toppad_last = 0;

__attribute__((visibility("hidden"))) int g_p_toppad_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_toppad_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_p_toppad_applied = 0;
__attribute__((visibility("hidden"))) double g_p_toppad_last = 0;

// Label typography splice state
__attribute__((visibility("hidden"))) int g_labelsz_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_labelsz_scale_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_labelsz_hits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_labelsz_applied = 0;
__attribute__((visibility("hidden"))) double g_labelsz_last = 0;

// Stage 1/2 split-layout orientation reload & synchronous hot-swap state
__attribute__((visibility("hidden"))) int g_split_en = 0;
__attribute__((visibility("hidden"))) int g_rotswap_en = 1;
__attribute__((visibility("hidden"))) int g_hotswap_ready = 0;
__attribute__((visibility("hidden"))) int32_t g_pending_pop_bytes = 0;
__attribute__((visibility("hidden"))) uintptr_t g_on_mode_change_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_check_orient_ret_pc = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_model_mgr_off = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_state_mgr_off = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_grid_ctrl_off = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_ws_ctrl_off = 0;
__attribute__((visibility("hidden"))) uint32_t g_static_model_proc_off = 0;

__attribute__((visibility("hidden"))) uintptr_t g_ws_gen_empty_screen_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_ws_add_screen_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_ws_reorder_screens_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_ws_bind_screen_removed_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_rxlist_add_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_rx_refresh_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_cell_update_occupied_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_proc_rebuild_region_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_get_db_orient_key_addr = 0;
__attribute__((visibility("hidden"))) uintptr_t g_save_db_orient_addr = 0;

struct DartRegs {
    uint64_t x0;
    uint64_t x15;
    uint64_t x21;
    uint64_t x22;
    uint64_t x26;
    uint64_t x27;
    uint64_t x28;
    uint64_t x29;
};

enum HotSwapAction : int32_t {
    kHsReturnNormal = 0,
    kHsFallbackReload = 1,
    kHsCallDart = 2,
};

struct HotSwapCall {
    int32_t action;
    int32_t pop_stack_bytes;
    uint64_t target;
    uint64_t x1;
    uint64_t x2;
    uint64_t x3;
    uint64_t x4;
    uint64_t x5;
    uint64_t x6;
    uint64_t stack0;
    uint64_t stack1;
};

extern "C" void kpad_orient_dispatch(DartRegs *regs, HotSwapCall *out);
extern "C" void kpad_pre_load_data(uint64_t x26, uint64_t x28);

__attribute__((visibility("hidden"))) void hc_build_children_entry();
__attribute__((visibility("hidden"))) void hc_load_data_entry();
__attribute__((visibility("hidden"))) void hc_snap_entry();
__attribute__((visibility("hidden"))) void hc_dock_d0_entry();
__attribute__((visibility("hidden"))) void hc_dock_d1_entry();
__attribute__((visibility("hidden"))) void hc_dockgap_entry();
__attribute__((visibility("hidden"))) void hc_dockh_scale_d1_entry();
__attribute__((visibility("hidden"))) void hc_dockh_scale_d2_entry();
__attribute__((visibility("hidden"))) void hc_dockrecent_entry();
__attribute__((visibility("hidden"))) void hc_right_icon_entry();
__attribute__((visibility("hidden"))) void hc_allapps_tap_entry();
__attribute__((visibility("hidden"))) void hc_allapps_gate_entry();
__attribute__((visibility("hidden"))) void hc_toppad_entry();
__attribute__((visibility("hidden"))) void hc_labelsz_h_entry();
__attribute__((visibility("hidden"))) void hc_labelsz_c_entry();
__attribute__((visibility("hidden"))) void hc_orient_reload_entry();
__attribute__((visibility("hidden"))) void hc_p_dockh_entry();
__attribute__((visibility("hidden"))) void hc_calc_hmargin_entry();
__attribute__((visibility("hidden"))) void hc_calc_minh_entry();
__attribute__((visibility("hidden"))) void hc_screen_mb_entry();
} // extern "C"

// Dart ABI rules:
//   - x15 is the Dart stack pointer; spills live on x15, not sp.
//   - x9, x10, x11, NZCV, and q0/q1 are preserved across hc_build_children_entry.
//   - x16/x17 are scratch, x28 is compressed heap base.
//   - Tail-jump to g_build_children_orig preserves caller LR for Dart stack maps.
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".global hc_build_children_entry\n"
    "hc_build_children_entry:\n"
    "  stp x9, x10, [x15, #-16]!\n"
    "  mrs x9, nzcv\n"
    "  stp x9, x11, [x15, #-16]!\n"
    "  stp q0, q1, [x15, #-32]!\n"
    "  adrp x9, g_cfg_en\n"
    "  add x9, x9, :lo12:g_cfg_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 99f\n"
    "  cmp x3, #0x10000\n"
    "  b.lo 99f\n"
    "  ldur d0, [x3, #0x2b]\n"
    "  adrp x9, g_cfg_min_bits\n"
    "  add x9, x9, :lo12:g_cfg_min_bits\n"
    "  ldr d1, [x9]\n"
    "  fcmp d0, d1\n"
    "  b.le 99f\n"
    "  ldur x10, [x3, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 60f\n"
    "  cmp x10, #4\n"
    "  b.eq 70f\n"
    "  cmp x10, #5\n"
    "  b.eq 70f\n"
    "  b 99f\n"

    // --- Landscape (6 columns) ---
    "60:\n"
    "  adrp x9, g_cur_is_portrait\n"
    "  add x9, x9, :lo12:g_cur_is_portrait\n"
    "  str wzr, [x9]\n"
    "  adrp x9, g_cfg_bits\n"
    "  add x9, x9, :lo12:g_cfg_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x2b]\n"
    "  adrp x9, g_rows_en\n"
    "  add x9, x9, :lo12:g_rows_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 1f\n"
    "  adrp x9, g_rows_val\n"
    "  add x9, x9, :lo12:g_rows_val\n"
    "  ldr x10, [x9]\n"
    "  stur x10, [x3, #0x23]\n"
    "1:\n"
    "  adrp x9, g_cellh_en\n"
    "  add x9, x9, :lo12:g_cellh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_cellh_bits\n"
    "  add x9, x9, :lo12:g_cellh_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x33]\n"
    "2:\n"
    "  ldur w16, [x3, #0x3b]\n"
    "  add x16, x16, x28, lsl #32\n"
    "  cmp x16, #0x10000\n"
    "  b.lo 3f\n"
    "  adrp x9, g_cfg_pad_en\n"
    "  add x9, x9, :lo12:g_cfg_pad_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 3f\n"
    "  adrp x9, g_cfg_pad_bits\n"
    "  add x9, x9, :lo12:g_cfg_pad_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0x7]\n"
    "  ldur d1, [x16, #0x17]\n"
    "  fcmp d1, #0.0\n"
    "  b.ge 5f\n"
    "  fneg d1, d0\n"
    "  stur d1, [x16, #0x17]\n"
    "  b 3f\n"
    "5:\n"
    "  stur d0, [x16, #0x17]\n"
    "3:\n"
    "  adrp x9, g_icon_en\n"
    "  add x9, x9, :lo12:g_icon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 6f\n"
    "  adrp x9, g_icon_bits\n"
    "  add x9, x9, :lo12:g_icon_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x77]\n"
    "6:\n"
    "  adrp x9, g_dockh_en\n"
    "  add x9, x9, :lo12:g_dockh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 61f\n"
    "  adrp x9, g_dockh_bits\n"
    "  add x9, x9, :lo12:g_dockh_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x4b]\n"
    "61:\n"
    "  adrp x9, g_l_indh_en\n"
    "  add x9, x9, :lo12:g_l_indh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 62f\n"
    "  adrp x9, g_l_indh_bits\n"
    "  add x9, x9, :lo12:g_l_indh_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x53]\n"
    "62:\n"
    "  ldur w16, [x3, #0x6b]\n"
    "  add x16, x16, x28, lsl #32\n"
    "  cmp x16, #0x10000\n"
    "  b.lo 7f\n"
    "  adrp x9, g_icon_en\n"
    "  add x9, x9, :lo12:g_icon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 8f\n"
    "  adrp x9, g_icon_bits\n"
    "  add x9, x9, :lo12:g_icon_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0x17]\n"
    "8:\n"
    "  adrp x9, g_icontop_en\n"
    "  add x9, x9, :lo12:g_icontop_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 7f\n"
    "  adrp x9, g_icontop_bits\n"
    "  add x9, x9, :lo12:g_icontop_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0x1f]\n"
    "7:\n"
    "  adrp x9, g_cfg_patches\n"
    "  add x9, x9, :lo12:g_cfg_patches\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  b 99f\n"

    // --- Portrait (4/5 columns) ---
    "70:\n"
    "  adrp x9, g_cur_is_portrait\n"
    "  add x9, x9, :lo12:g_cur_is_portrait\n"
    "  mov w10, #1\n"
    "  str w10, [x9]\n"
    "  adrp x9, g_p_cellw_en\n"
    "  add x9, x9, :lo12:g_p_cellw_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 71f\n"
    "  adrp x9, g_p_cellw_bits\n"
    "  add x9, x9, :lo12:g_p_cellw_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x2b]\n"
    "71:\n"
    "  adrp x9, g_p_cellh_en\n"
    "  add x9, x9, :lo12:g_p_cellh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 72f\n"
    "  adrp x9, g_p_cellh_bits\n"
    "  add x9, x9, :lo12:g_p_cellh_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x33]\n"
    "72:\n"
    "  adrp x9, g_p_toppad_en\n"
    "  add x9, x9, :lo12:g_p_toppad_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 721f\n"
    "  ldur w16, [x3, #0x3b]\n"
    "  add x16, x16, x28, lsl #32\n"
    "  cmp x16, #0x10000\n"
    "  b.lo 721f\n"
    "  adrp x9, g_p_toppad_bits\n"
    "  add x9, x9, :lo12:g_p_toppad_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0xf]\n"
    "721:\n"
    "  adrp x9, g_p_pad_en\n"
    "  add x9, x9, :lo12:g_p_pad_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 73f\n"
    "  ldur w16, [x3, #0x3b]\n"
    "  add x16, x16, x28, lsl #32\n"
    "  cmp x16, #0x10000\n"
    "  b.lo 73f\n"
    "  adrp x9, g_p_pad_bits\n"
    "  add x9, x9, :lo12:g_p_pad_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0x7]\n"
    "  ldur d1, [x16, #0x17]\n"
    "  fcmp d1, #0.0\n"
    "  b.ge 74f\n"
    "  fneg d1, d0\n"
    "  stur d1, [x16, #0x17]\n"
    "  b 73f\n"
    "74:\n"
    "  stur d0, [x16, #0x17]\n"
    "73:\n"
    "  adrp x9, g_p_icon_en\n"
    "  add x9, x9, :lo12:g_p_icon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 75f\n"
    "  adrp x9, g_p_icon_bits\n"
    "  add x9, x9, :lo12:g_p_icon_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x77]\n"
    "75:\n"
    "  adrp x9, g_p_dockh_en\n"
    "  add x9, x9, :lo12:g_p_dockh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 751f\n"
    "  adrp x9, g_p_dockh_bits\n"
    "  add x9, x9, :lo12:g_p_dockh_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x4b]\n"
    "751:\n"
    "  adrp x9, g_p_indh_en\n"
    "  add x9, x9, :lo12:g_p_indh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 752f\n"
    "  adrp x9, g_p_indh_bits\n"
    "  add x9, x9, :lo12:g_p_indh_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x3, #0x53]\n"
    "752:\n"
    "  ldur w16, [x3, #0x6b]\n"
    "  add x16, x16, x28, lsl #32\n"
    "  cmp x16, #0x10000\n"
    "  b.lo 77f\n"
    "  adrp x9, g_p_icon_en\n"
    "  add x9, x9, :lo12:g_p_icon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 76f\n"
    "  adrp x9, g_p_icon_bits\n"
    "  add x9, x9, :lo12:g_p_icon_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0x17]\n"
    "76:\n"
    "  adrp x9, g_p_icontop_en\n"
    "  add x9, x9, :lo12:g_p_icontop_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 77f\n"
    "  adrp x9, g_p_icontop_bits\n"
    "  add x9, x9, :lo12:g_p_icontop_bits\n"
    "  ldr d0, [x9]\n"
    "  stur d0, [x16, #0x1f]\n"
    "77:\n"
    "  adrp x9, g_p_patches\n"
    "  add x9, x9, :lo12:g_p_patches\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"

    "99:\n"
    "  ldp q0, q1, [x15], #32\n"
    "  ldp x9, x11, [x15], #16\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [x15], #16\n"
    "  adrp x16, g_build_children_orig\n"
    "  add x16, x16, :lo12:g_build_children_orig\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Icon size snapshot splice (ShortcutConfigManager.initConfig) ---
    // x0 = live GridConfig. The four displaced words load IconConfig.iconSize
    // (+0x6b -> +0x17) into d0 and spill it to the frame slot that initConfig
    // snapshots as launcherIconWidth/Height. The stub replays them, swaps the
    // module's icon size into d0 and into the live IconConfig / GridConfig
    // (6 columns -> landscape, 4 columns -> portrait), then tail-jumps to the
    // resume word. No calls, no allocation, x0 is preserved.
    ".p2align 4\n"
    ".global hc_snap_entry\n"
    "hc_snap_entry:\n"
    "  ldur w1, [x0, #0x6b]\n"
    "  add x1, x1, x28, lsl #32\n"
    "  ldur d0, [x1, #0x17]\n"
    "  stp x9, x10, [x15, #-16]!\n"
    "  mrs x9, nzcv\n"
    "  stp x9, x11, [x15, #-16]!\n"
    "  stp q1, q2, [x15, #-32]!\n"
    "  adrp x9, g_snap_hits\n"
    "  add x9, x9, :lo12:g_snap_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  adrp x9, g_snap_last\n"
    "  add x9, x9, :lo12:g_snap_last\n"
    "  str d0, [x9]\n"
    "  adrp x9, g_snap_en\n"
    "  add x9, x9, :lo12:g_snap_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  cmp x1, #0x10000\n"
    "  b.lo 9f\n"
    "  fmov d1, #20.0\n"
    "  fcmp d0, d1\n"
    "  b.le 9f\n"
    "  mov x9, #0x405e\n"  // 120.0 is outside the fmov immediate range
    "  lsl x9, x9, #48\n"
    "  fmov d1, x9\n"
    "  fcmp d0, d1\n"
    "  b.ge 9f\n"
    "  ldur d1, [x0, #0x2b]\n"
    "  adrp x9, g_cfg_min_bits\n"
    "  add x9, x9, :lo12:g_cfg_min_bits\n"
    "  ldr d2, [x9]\n"
    "  fcmp d1, d2\n"
    "  b.le 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 60f\n"
    "  cmp x10, #4\n"
    "  b.eq 70f\n"
    "  cmp x10, #5\n"
    "  b.eq 70f\n"
    "  b 9f\n"
    "60:\n"
    "  adrp x9, g_icon_en\n"
    "  add x9, x9, :lo12:g_icon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_icon_bits\n"
    "  add x9, x9, :lo12:g_icon_bits\n"
    "  ldr d2, [x9]\n"
    "  b 80f\n"
    "70:\n"
    "  adrp x9, g_p_icon_en\n"
    "  add x9, x9, :lo12:g_p_icon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_icon_bits\n"
    "  add x9, x9, :lo12:g_p_icon_bits\n"
    "  ldr d2, [x9]\n"
    "80:\n"
    "  mov v0.16b, v2.16b\n"
    "  adrp x9, g_snap_live_en\n"
    "  add x9, x9, :lo12:g_snap_live_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 81f\n"
    "  stur d2, [x1, #0x17]\n"
    "  stur d2, [x0, #0x77]\n"
    "  cmp x10, #6\n"
    "  b.eq 82f\n"
    "  cmp x10, #4\n"
    "  b.eq 83f\n"
    "  cmp x10, #5\n"
    "  b.eq 83f\n"
    "  b 81f\n"
    "82:\n"
    "  adrp x9, g_cur_is_portrait\n"
    "  add x9, x9, :lo12:g_cur_is_portrait\n"
    "  str wzr, [x9]\n"
    "  adrp x9, g_dockh_en\n"
    "  add x9, x9, :lo12:g_dockh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 821f\n"
    "  adrp x9, g_dockh_bits\n"
    "  add x9, x9, :lo12:g_dockh_bits\n"
    "  ldr d2, [x9]\n"
    "  stur d2, [x0, #0x4b]\n"
    "821:\n"
    "  adrp x9, g_l_indh_en\n"
    "  add x9, x9, :lo12:g_l_indh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 81f\n"
    "  adrp x9, g_l_indh_bits\n"
    "  add x9, x9, :lo12:g_l_indh_bits\n"
    "  ldr d2, [x9]\n"
    "  stur d2, [x0, #0x53]\n"
    "  b 81f\n"
    "83:\n"
    "  adrp x9, g_cur_is_portrait\n"
    "  add x9, x9, :lo12:g_cur_is_portrait\n"
    "  mov w10, #1\n"
    "  str w10, [x9]\n"
    "  adrp x9, g_p_dockh_en\n"
    "  add x9, x9, :lo12:g_p_dockh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 831f\n"
    "  adrp x9, g_p_dockh_bits\n"
    "  add x9, x9, :lo12:g_p_dockh_bits\n"
    "  ldr d2, [x9]\n"
    "  stur d2, [x0, #0x4b]\n"
    "831:\n"
    "  adrp x9, g_p_indh_en\n"
    "  add x9, x9, :lo12:g_p_indh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 81f\n"
    "  adrp x9, g_p_indh_bits\n"
    "  add x9, x9, :lo12:g_p_indh_bits\n"
    "  ldr d2, [x9]\n"
    "  stur d2, [x0, #0x53]\n"
    "81:\n"
    "  adrp x9, g_snap_applied\n"
    "  add x9, x9, :lo12:g_snap_applied\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  stur d0, [x29, #-0x58]\n"
    "  ldp q1, q2, [x15], #32\n"
    "  ldp x9, x11, [x15], #16\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [x15], #16\n"
    "  adrp x16, g_snap_resume\n"
    "  add x16, x16, :lo12:g_snap_resume\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Dock icon size decoupling leaf stubs (HotSeatsConstants2._dockGridConfig callers) ---
    // x0 = GridConfig, x1 = IconConfig. Replays ldur d0/d1, [x1, #0x17] and
    // swaps in dockicon (6 cols) or pdockicon (4 cols) without touching x30.
    ".p2align 4\n"
    ".global hc_dock_d0_entry\n"
    "hc_dock_d0_entry:\n"
    "  ldur d0, [x1, #0x17]\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  stp d1, d2, [sp, #24]\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  ldur d1, [x0, #0x2b]\n"
    "  adrp x9, g_cfg_min_bits\n"
    "  add x9, x9, :lo12:g_cfg_min_bits\n"
    "  ldr d2, [x9]\n"
    "  fcmp d1, d2\n"
    "  b.le 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 6f\n"
    "  cmp x10, #4\n"
    "  b.eq 4f\n"
    "  cmp x10, #5\n"
    "  b.eq 4f\n"
    "  b 9f\n"
    "6:\n"
    "  adrp x9, g_dockicon_en\n"
    "  add x9, x9, :lo12:g_dockicon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_dockicon_bits\n"
    "  add x9, x9, :lo12:g_dockicon_bits\n"
    "  ldr d0, [x9]\n"
    "  b 8f\n"
    "4:\n"
    "  adrp x9, g_p_dockicon_en\n"
    "  add x9, x9, :lo12:g_p_dockicon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dockicon_bits\n"
    "  add x9, x9, :lo12:g_p_dockicon_bits\n"
    "  ldr d0, [x9]\n"
    "8:\n"
    "  adrp x9, g_dockicon_hits\n"
    "  add x9, x9, :lo12:g_dockicon_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldp d1, d2, [sp, #24]\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  ret\n"

    ".p2align 4\n"
    ".global hc_dock_d1_entry\n"
    "hc_dock_d1_entry:\n"
    "  ldur d1, [x1, #0x17]\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  stp d0, d2, [sp, #24]\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  ldur d0, [x0, #0x2b]\n"
    "  adrp x9, g_cfg_min_bits\n"
    "  add x9, x9, :lo12:g_cfg_min_bits\n"
    "  ldr d2, [x9]\n"
    "  fcmp d0, d2\n"
    "  b.le 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 6f\n"
    "  cmp x10, #4\n"
    "  b.eq 4f\n"
    "  cmp x10, #5\n"
    "  b.eq 4f\n"
    "  b 9f\n"
    "6:\n"
    "  adrp x9, g_dockicon_en\n"
    "  add x9, x9, :lo12:g_dockicon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_dockicon_bits\n"
    "  add x9, x9, :lo12:g_dockicon_bits\n"
    "  ldr d1, [x9]\n"
    "  b 8f\n"
    "4:\n"
    "  adrp x9, g_p_dockicon_en\n"
    "  add x9, x9, :lo12:g_p_dockicon_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dockicon_bits\n"
    "  add x9, x9, :lo12:g_p_dockicon_bits\n"
    "  ldr d1, [x9]\n"
    "8:\n"
    "  adrp x9, g_dockicon_hits\n"
    "  add x9, x9, :lo12:g_dockicon_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldp d0, d2, [sp, #24]\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  ret\n"

    // --- Dock gap paddingRatio trampoline (orientation-decoupled double in d1) ---
    ".p2align 4\n"
    ".global hc_dockgap_entry\n"
    "hc_dockgap_entry:\n"
    "  sub sp, sp, #32\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  adrp x9, g_dockgap_stock_bits\n"
    "  add x9, x9, :lo12:g_dockgap_stock_bits\n"
    "  ldr d1, [x9]\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 6f\n"
    "  cmp x10, #4\n"
    "  b.eq 4f\n"
    "  cmp x10, #5\n"
    "  b.eq 4f\n"
    "  b 9f\n"
    "6:\n"
    "  adrp x9, g_dockgap_en\n"
    "  add x9, x9, :lo12:g_dockgap_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_dockgap_bits\n"
    "  add x9, x9, :lo12:g_dockgap_bits\n"
    "  ldr d1, [x9]\n"
    "  b 8f\n"
    "4:\n"
    "  adrp x9, g_pdockgap_en\n"
    "  add x9, x9, :lo12:g_pdockgap_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_pdockgap_bits\n"
    "  add x9, x9, :lo12:g_pdockgap_bits\n"
    "  ldr d1, [x9]\n"
    "8:\n"
    "  adrp x9, g_dockgap_hits\n"
    "  add x9, x9, :lo12:g_dockgap_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #32\n"
    "  ret\n"

    // --- Dock height scale trampolines (orientation-decoupled double in d1 or d2) ---
    // Replaces `ldr d1/d2, [x17, #O]` (stock 1.35x) right after `bl _dockGridConfig` + iconSize load.
    // x0 = GridConfig ([x0, #0x1b] = cols: 6 landscape, 4/5 portrait).
    ".p2align 4\n"
    ".global hc_dockh_scale_d1_entry\n"
    "hc_dockh_scale_d1_entry:\n"
    "  adrp x17, g_dockh_scale_pool_off\n"
    "  add x17, x17, :lo12:g_dockh_scale_pool_off\n"
    "  ldr w17, [x17]\n"
    "  ldr d1, [x27, x17]\n"
    "  sub sp, sp, #32\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 6f\n"
    "  cmp x10, #4\n"
    "  b.eq 4f\n"
    "  cmp x10, #5\n"
    "  b.eq 4f\n"
    "  b 9f\n"
    "6:\n"
    "  adrp x9, g_dockh_scale_en\n"
    "  add x9, x9, :lo12:g_dockh_scale_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_dockh_scale_bits\n"
    "  add x9, x9, :lo12:g_dockh_scale_bits\n"
    "  ldr d1, [x9]\n"
    "  b 8f\n"
    "4:\n"
    "  adrp x9, g_p_dockh_scale_en\n"
    "  add x9, x9, :lo12:g_p_dockh_scale_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dockh_scale_bits\n"
    "  add x9, x9, :lo12:g_p_dockh_scale_bits\n"
    "  ldr d1, [x9]\n"
    "8:\n"
    "  adrp x9, g_dockh_scale_hits\n"
    "  add x9, x9, :lo12:g_dockh_scale_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #32\n"
    "  ret\n"

    ".p2align 4\n"
    ".global hc_dockh_scale_d2_entry\n"
    "hc_dockh_scale_d2_entry:\n"
    "  adrp x17, g_dockh_scale_pool_off\n"
    "  add x17, x17, :lo12:g_dockh_scale_pool_off\n"
    "  ldr w17, [x17]\n"
    "  ldr d2, [x27, x17]\n"
    "  sub sp, sp, #32\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 6f\n"
    "  cmp x10, #4\n"
    "  b.eq 4f\n"
    "  cmp x10, #5\n"
    "  b.eq 4f\n"
    "  b 9f\n"
    "6:\n"
    "  adrp x9, g_dockh_scale_en\n"
    "  add x9, x9, :lo12:g_dockh_scale_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_dockh_scale_bits\n"
    "  add x9, x9, :lo12:g_dockh_scale_bits\n"
    "  ldr d2, [x9]\n"
    "  b 8f\n"
    "4:\n"
    "  adrp x9, g_p_dockh_scale_en\n"
    "  add x9, x9, :lo12:g_p_dockh_scale_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dockh_scale_bits\n"
    "  add x9, x9, :lo12:g_p_dockh_scale_bits\n"
    "  ldr d2, [x9]\n"
    "8:\n"
    "  adrp x9, g_dockh_scale_hits\n"
    "  add x9, x9, :lo12:g_dockh_scale_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #32\n"
    "  ret\n"

    // --- Dock recent apps maxCount trampoline (orientation-decoupled unboxed int64 in x3 & x5) ---
    // Replaces `mov x3, x5` (convergence point of all maxCount paths) right before
    // `stur x5, [x29, #-0xb0]; bl <truncate>` in Dock_HotSeatsRecentsProvider._fetchAndProcessRecommendItems.
    // Preserves x0, x1, x2, x4, x9, x10, nzcv; updates x3 & x5; x16/x30 are dead before `bl`.
    ".p2align 4\n"
    ".global hc_dockrecent_entry\n"
    "hc_dockrecent_entry:\n"
    "  mov x3, x5\n"
    "  sub sp, sp, #32\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  cbz x5, 9f\n"
    "  adrp x9, g_cur_is_portrait\n"
    "  add x9, x9, :lo12:g_cur_is_portrait\n"
    "  ldr w9, [x9]\n"
    "  cbnz w9, 4f\n"
    "  adrp x9, g_dockrecent_val\n"
    "  add x9, x9, :lo12:g_dockrecent_val\n"
    "  ldr w10, [x9]\n"
    "  b 7f\n"
    "4:\n"
    "  adrp x9, g_pdockrecent_val\n"
    "  add x9, x9, :lo12:g_pdockrecent_val\n"
    "  ldr w10, [x9]\n"
    "7:\n"
    "  tbnz w10, #31, 9f\n"
    "  mov x5, x10\n"
    "  mov x3, x10\n"
    "  adrp x9, g_dockrecent_hits\n"
    "  add x9, x9, :lo12:g_dockrecent_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #32\n"
    "  ret\n"

    // --- Dock far-right App Library icon dispatcher (GC-safe tail-call) ---
    // Installed at `bl createHomeIcon` inside right_group_build (x30 = genuine Dart return PC).
    // When !isLaptopMode, tail-calls allapps_icon_factory; when isLaptopMode, tail-calls home_factory.
    // Preserves x1 (startIndex+1 for home_factory), x15, x22, x26-x30.
    ".p2align 4\n"
    ".global hc_right_icon_entry\n"
    "hc_right_icon_entry:\n"
    "  adrp x9, g_static_state_mgr_off\n"
    "  add x9, x9, :lo12:g_static_state_mgr_off\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 2f\n"
    "  ldr x10, [x26, #0x78]\n"
    "  cmp x10, #0x10000\n"
    "  b.lo 2f\n"
    "  ldr x10, [x10, x9]\n"
    "  ldr x16, [x27, #0x40]\n"
    "  cmp w10, w16\n"
    "  b.eq 2f\n"
    "  cmp w10, w22\n"
    "  b.eq 2f\n"
    "  ldur w10, [x10, #0x7b]\n"
    "  add x10, x10, x28, lsl #32\n"
    "  cmp w10, w22\n"
    "  b.eq 2f\n"
    "  ldur w10, [x10, #0x13]\n"
    "  tbz w10, #4, 2f\n"
    "  adrp x16, g_dockallapps_hits\n"
    "  add x16, x16, :lo12:g_dockallapps_hits\n"
    "  ldr x9, [x16]\n"
    "  add x9, x9, #1\n"
    "  str x9, [x16]\n"
    "  adrp x16, g_allapps_factory_addr\n"
    "  add x16, x16, :lo12:g_allapps_factory_addr\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"
    "2:\n"
    "  adrp x16, g_home_factory_addr\n"
    "  add x16, x16, :lo12:g_home_factory_addr\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Dock App Library tap handler (HotseatLaptopModeHelper.onAllAppsIconTap non-laptop branch) ---
    // Unwinds onAllAppsIconTap's frame and tail-calls LauncherStateManager.goToState(lsm, target, true).
    // Toggles between LauncherState.allApps and LauncherState.normal.
    ".p2align 4\n"
    ".global hc_allapps_tap_entry\n"
    "hc_allapps_tap_entry:\n"
    "  ldr x9, [x26, #0x78]\n"
    "  cmp x9, #0x10000\n"
    "  b.lo 9f\n"
    "  ldr x16, [x27, #0x40]\n"
    "  adrp x10, g_static_lsm_off\n"
    "  add x10, x10, :lo12:g_static_lsm_off\n"
    "  ldr w10, [x10]\n"
    "  cbz w10, 9f\n"
    "  ldr x1, [x9, x10]\n"
    "  cmp w1, w16\n"
    "  b.eq 9f\n"
    "  cmp w1, w22\n"
    "  b.eq 9f\n"
    "  adrp x10, g_static_state_allapps_off\n"
    "  add x10, x10, :lo12:g_static_state_allapps_off\n"
    "  ldr w10, [x10]\n"
    "  cbz w10, 9f\n"
    "  ldr x2, [x9, x10]\n"
    "  cmp w2, w16\n"
    "  b.eq 9f\n"
    "  cmp w2, w22\n"
    "  b.eq 9f\n"
    "  adrp x10, g_static_state_normal_off\n"
    "  add x10, x10, :lo12:g_static_state_normal_off\n"
    "  ldr w10, [x10]\n"
    "  cbz w10, 9f\n"
    "  ldr x3, [x9, x10]\n"
    "  cmp w3, w16\n"
    "  b.eq 9f\n"
    "  cmp w3, w22\n"
    "  b.eq 9f\n"
    "  ldur w10, [x1, #0x57]\n"
    "  cmp w10, w2\n"
    "  b.ne 1f\n"
    "  mov x2, x3\n"
    "1:\n"
    "  adrp x9, g_allapps_tap_hits\n"
    "  add x9, x9, :lo12:g_allapps_tap_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  add x3, x22, #0x20\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  adrp x16, g_goto_state_addr\n"
    "  add x16, x16, :lo12:g_goto_state_addr\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"
    "9:\n"
    "  mov x0, x22\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  ret\n"

    // --- Gate onAllAppsIconTap's Get.isRegistered<LaptopAllAppsController>() ---
    // Installed at `bl Get.isRegistered` (p[4] = tap_skip_va - 23*4).
    // When !isLaptopMode, returns Dart false (x22 + 0x30) so `tbnz w0, #4` branches to hc_allapps_tap_entry.
    // When isLaptopMode, tail-calls original Get.isRegistered with genuine Dart x30 intact.
    ".p2align 4\n"
    ".global hc_allapps_gate_entry\n"
    "hc_allapps_gate_entry:\n"
    "  adrp x9, g_static_state_mgr_off\n"
    "  add x9, x9, :lo12:g_static_state_mgr_off\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 2f\n"
    "  ldr x10, [x26, #0x78]\n"
    "  cmp x10, #0x10000\n"
    "  b.lo 2f\n"
    "  ldr x10, [x10, x9]\n"
    "  ldr x16, [x27, #0x40]\n"
    "  cmp w10, w16\n"
    "  b.eq 2f\n"
    "  cmp w10, w22\n"
    "  b.eq 2f\n"
    "  ldur w10, [x10, #0x7b]\n"
    "  add x10, x10, x28, lsl #32\n"
    "  cmp w10, w22\n"
    "  b.eq 2f\n"
    "  ldur w10, [x10, #0x13]\n"
    "  tbz w10, #4, 2f\n"
    "  add x0, x22, #0x30\n"
    "  ret\n"
    "2:\n"
    "  adrp x16, g_is_registered_addr\n"
    "  add x16, x16, :lo12:g_is_registered_addr\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Top padding splice (GridController._onActiveGridConfigChanged) ---
    ".p2align 4\n"
    ".global hc_toppad_entry\n"
    "hc_toppad_entry:\n"
    "  ldur x4, [x29, #-0x10]\n"
    "  ldur w2, [x4, #0x3b]\n"
    "  add x2, x2, x28, lsl #32\n"
    "  ldur d0, [x2, #0xf]\n"
    "  sub sp, sp, #80\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  stp x9, x11, [sp, #16]\n"
    "  stp q1, q2, [sp, #32]\n"
    "  adrp x9, g_toppad_hits\n"
    "  add x9, x9, :lo12:g_toppad_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  cmp x4, #0x10000\n"
    "  b.lo 1f\n"
    "  ldur d1, [x4, #0x2b]\n"
    "  adrp x9, g_cfg_min_bits\n"
    "  add x9, x9, :lo12:g_cfg_min_bits\n"
    "  ldr d2, [x9]\n"
    "  fcmp d1, d2\n"
    "  b.le 1f\n"
    "  ldur x10, [x4, #0x1b]\n"
    "  cmp x10, #4\n"
    "  b.eq 2f\n"
    "  cmp x10, #5\n"
    "  b.eq 2f\n"
    "  cmp x10, #6\n"
    "  b.ne 1f\n"
    "  adrp x9, g_toppad_en\n"
    "  add x9, x9, :lo12:g_toppad_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 1f\n"
    "  adrp x9, g_toppad_bits\n"
    "  add x9, x9, :lo12:g_toppad_bits\n"
    "  ldr d1, [x9]\n"
    "  fadd d0, d0, d1\n"
    "  adrp x9, g_toppad_last\n"
    "  add x9, x9, :lo12:g_toppad_last\n"
    "  str d0, [x9]\n"
    "  adrp x9, g_toppad_applied\n"
    "  add x9, x9, :lo12:g_toppad_applied\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  b 1f\n"
    "2:\n"
    "  adrp x9, g_p_toppad_en\n"
    "  add x9, x9, :lo12:g_p_toppad_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 1f\n"
    "  adrp x9, g_p_toppad_bits\n"
    "  add x9, x9, :lo12:g_p_toppad_bits\n"
    "  ldr d0, [x9]\n"
    "  adrp x9, g_p_toppad_last\n"
    "  add x9, x9, :lo12:g_p_toppad_last\n"
    "  str d0, [x9]\n"
    "  adrp x9, g_p_toppad_applied\n"
    "  add x9, x9, :lo12:g_p_toppad_applied\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "1:\n"
    "  ldp q1, q2, [sp, #32]\n"
    "  ldp x9, x11, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #80\n"
    "  adrp x16, g_toppad_resume\n"
    "  add x16, x16, :lo12:g_toppad_resume\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Portrait Dock iconHeight splice (HotSeatsConstants2.iconHeight) ---
    ".p2align 4\n"
    ".global hc_p_dockh_entry\n"
    "hc_p_dockh_entry:\n"
    "  adrp x17, g_p_dockh_pool_off\n"
    "  add x17, x17, :lo12:g_p_dockh_pool_off\n"
    "  ldr w17, [x17]\n"
    "  ldr d2, [x27, x17]\n"
    "  fmul d0, d1, d2\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  stp d3, d4, [sp, #24]\n"
    "  cmp x0, #0x10000\n"
    "  b.lo 9f\n"
    "  ldur d3, [x0, #0x2b]\n"
    "  adrp x9, g_cfg_min_bits\n"
    "  add x9, x9, :lo12:g_cfg_min_bits\n"
    "  ldr d4, [x9]\n"
    "  fcmp d3, d4\n"
    "  b.le 9f\n"
    "  ldur x10, [x0, #0x1b]\n"
    "  cmp x10, #6\n"
    "  b.eq 2f\n"
    "  cmp x10, #4\n"
    "  b.eq 1f\n"
    "  cmp x10, #5\n"
    "  b.ne 9f\n"
    "1:\n"
    "  adrp x9, g_p_dockh_splice_en\n"
    "  add x9, x9, :lo12:g_p_dockh_splice_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dockh_bits\n"
    "  add x9, x9, :lo12:g_p_dockh_bits\n"
    "  ldr d0, [x9]\n"
    "  adrp x9, g_p_dockh_hits\n"
    "  add x9, x9, :lo12:g_p_dockh_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  b 9f\n"
    "2:\n"
    "  adrp x9, g_l_dockh_splice_en\n"
    "  add x9, x9, :lo12:g_l_dockh_splice_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_l_dockh_bits\n"
    "  add x9, x9, :lo12:g_l_dockh_bits\n"
    "  ldr d0, [x9]\n"
    "  adrp x9, g_l_dockh_hits\n"
    "  add x9, x9, :lo12:g_l_dockh_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldp d3, d4, [sp, #24]\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  mov x15, x29\n"
    "  adrp x16, g_p_dockh_resume\n"
    "  add x16, x16, :lo12:g_p_dockh_resume\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Decoupled Dock bottom margin epilogue (GridController.screenMarginBottom + 0x28) ---
    ".p2align 4\n"
    ".global hc_screen_mb_entry\n"
    "hc_screen_mb_entry:\n"
    "  adrp x9, g_cur_is_portrait\n"
    "  add x9, x9, :lo12:g_cur_is_portrait\n"
    "  ldr w9, [x9]\n"
    "  cbnz w9, 1f\n"
    "  adrp x9, g_dock_bottom_bits\n"
    "  add x9, x9, :lo12:g_dock_bottom_bits\n"
    "  ldr d0, [x9]\n"
    "  b 2f\n"
    "1:\n"
    "  adrp x9, g_p_dock_bottom_bits\n"
    "  add x9, x9, :lo12:g_p_dock_bottom_bits\n"
    "  ldr d0, [x9]\n"
    "2:\n"
    "  adrp x9, g_screen_mb_hits\n"
    "  add x9, x9, :lo12:g_screen_mb_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  ret\n"

    // --- Portrait Dock horizontal margin splice (HotseatLayoutCalculator.calculate) ---
    // d0 = available width, d1 live, d2 = horizontal margin. Portrait when 400 < d0 < 750.
    ".p2align 4\n"
    ".global hc_calc_hmargin_entry\n"
    "hc_calc_hmargin_entry:\n"
    "  adrp x17, g_calc_hmargin_pool_off\n"
    "  add x17, x17, :lo12:g_calc_hmargin_pool_off\n"
    "  ldr w17, [x17]\n"
    "  ldr d2, [x27, x17]\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  stp d4, d5, [sp, #24]\n"
    "  mov w10, #0\n"
    "  adrp x9, g_port_minw_bits\n"
    "  add x9, x9, :lo12:g_port_minw_bits\n"
    "  ldr d4, [x9]\n"
    "  fcmp d0, d4\n"
    "  b.le 8f\n"
    "  adrp x9, g_port_maxw_bits\n"
    "  add x9, x9, :lo12:g_port_maxw_bits\n"
    "  ldr d4, [x9]\n"
    "  fcmp d0, d4\n"
    "  b.ge 8f\n"
    "  mov w10, #1\n"
    "8:\n"
    "  adrp x9, g_calc_is_port\n"
    "  add x9, x9, :lo12:g_calc_is_port\n"
    "  str w10, [x9]\n"
    "  cbz w10, 9f\n"
    "  adrp x9, g_p_dock_hmargin_en\n"
    "  add x9, x9, :lo12:g_p_dock_hmargin_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dock_hmargin_bits\n"
    "  add x9, x9, :lo12:g_p_dock_hmargin_bits\n"
    "  ldr d2, [x9]\n"
    "  adrp x9, g_p_dock_hmargin_hits\n"
    "  add x9, x9, :lo12:g_p_dock_hmargin_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldp d4, d5, [sp, #24]\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  fsub d3, d0, d2\n"
    "  eor v0.16b, v0.16b, v0.16b\n"
    "  adrp x16, g_calc_hmargin_resume\n"
    "  add x16, x16, :lo12:g_calc_hmargin_resume\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Portrait Dock min scaled height splice (HotseatLayoutCalculator.calculate) ---
    // d1 = default cell height, d2 = scale, d4 = d1*d2 (floored to pdockminh in Portrait).
    ".p2align 4\n"
    ".global hc_calc_minh_entry\n"
    "hc_calc_minh_entry:\n"
    "  ldur x0, [x29, #-0x10]\n"
    "  ldur d1, [x0, #0xf]\n"
    "  ldur d2, [x29, #-0x30]\n"
    "  fmul d4, d1, d2\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  str x9, [sp, #16]\n"
    "  str d5, [sp, #24]\n"
    "  adrp x9, g_calc_is_port\n"
    "  add x9, x9, :lo12:g_calc_is_port\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 2f\n"
    "  adrp x9, g_p_dock_minh_en\n"
    "  add x9, x9, :lo12:g_p_dock_minh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_p_dock_minh_bits\n"
    "  add x9, x9, :lo12:g_p_dock_minh_bits\n"
    "  ldr d5, [x9]\n"
    "  fcmp d5, d1\n"
    "  b.le 1f\n"
    "  mov v5.16b, v1.16b\n"
    "1:\n"
    "  fcmp d4, d5\n"
    "  b.ge 9f\n"
    "  mov v4.16b, v5.16b\n"
    "  adrp x9, g_p_dock_minh_hits\n"
    "  add x9, x9, :lo12:g_p_dock_minh_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  b 9f\n"
    "2:\n"
    "  adrp x9, g_l_dockh_splice_en\n"
    "  add x9, x9, :lo12:g_l_dockh_splice_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 9f\n"
    "  adrp x9, g_l_dockh_bits\n"
    "  add x9, x9, :lo12:g_l_dockh_bits\n"
    "  ldr d5, [x9]\n"
    "  fmul d4, d5, d2\n"
    "  adrp x9, g_l_dockh_hits\n"
    "  add x9, x9, :lo12:g_l_dockh_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "9:\n"
    "  ldr d5, [sp, #24]\n"
    "  ldr x9, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  adrp x16, g_calc_minh_resume\n"
    "  add x16, x16, :lo12:g_calc_minh_resume\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"

    // --- Label font size splices (TextSizeConfigHandler / TextSizeConfig) ---
    ".p2align 4\n"
    ".global hc_labelsz_h_entry\n"
    "hc_labelsz_h_entry:\n"
    "  ldur x2, [x29, #-0x20]\n"
    "  sbfx x16, x2, #1, #31\n"
    "  scvtf d3, w16\n"
    "  fmul d0, d3, d2\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  stp x9, x11, [sp, #16]\n"
    "  str q1, [sp, #32]\n"
    "  adrp x9, g_labelsz_hits\n"
    "  add x9, x9, :lo12:g_labelsz_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  adrp x9, g_labelsz_en\n"
    "  add x9, x9, :lo12:g_labelsz_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 1f\n"
    "  adrp x9, g_labelsz_scale_bits\n"
    "  add x9, x9, :lo12:g_labelsz_scale_bits\n"
    "  ldr d1, [x9]\n"
    "  fmul d0, d0, d1\n"
    "  adrp x9, g_labelsz_last\n"
    "  add x9, x9, :lo12:g_labelsz_last\n"
    "  str d0, [x9]\n"
    "  adrp x9, g_labelsz_applied\n"
    "  add x9, x9, :lo12:g_labelsz_applied\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "1:\n"
    "  ldr q1, [sp, #32]\n"
    "  ldp x9, x11, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  ret\n"

    ".p2align 4\n"
    ".global hc_labelsz_c_entry\n"
    "hc_labelsz_c_entry:\n"
    "  sbfx x16, x0, #1, #31\n"
    "  scvtf d1, w16\n"
    "  fmul d0, d1, d0\n"
    "  sub sp, sp, #48\n"
    "  stp x9, x10, [sp, #0]\n"
    "  mrs x9, nzcv\n"
    "  stp x9, x11, [sp, #16]\n"
    "  str q1, [sp, #32]\n"
    "  adrp x9, g_labelsz_hits\n"
    "  add x9, x9, :lo12:g_labelsz_hits\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "  adrp x9, g_labelsz_en\n"
    "  add x9, x9, :lo12:g_labelsz_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 1f\n"
    "  adrp x9, g_labelsz_scale_bits\n"
    "  add x9, x9, :lo12:g_labelsz_scale_bits\n"
    "  ldr d1, [x9]\n"
    "  fmul d0, d0, d1\n"
    "  adrp x9, g_labelsz_last\n"
    "  add x9, x9, :lo12:g_labelsz_last\n"
    "  str d0, [x9]\n"
    "  adrp x9, g_labelsz_applied\n"
    "  add x9, x9, :lo12:g_labelsz_applied\n"
    "  ldr x10, [x9]\n"
    "  add x10, x10, #1\n"
    "  str x10, [x9]\n"
    "1:\n"
    "  ldr q1, [sp, #32]\n"
    "  ldp x9, x11, [sp, #16]\n"
    "  msr nzcv, x9\n"
    "  ldp x9, x10, [sp, #0]\n"
    "  add sp, sp, #48\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  ret\n"

    // --- Orientation layout hot-swap / reload trampoline (checkPadDataOrientationWhenLoading epilogue) ---
    ".p2align 4\n"
    ".global hc_orient_reload_entry\n"
    "hc_orient_reload_entry:\n"
    "  adrp x9, g_split_en\n"
    "  add x9, x9, :lo12:g_split_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, .Lsplit_normal_ret\n"
    "  adrp x10, g_pending_pop_bytes\n"
    "  add x10, x10, :lo12:g_pending_pop_bytes\n"
    "  ldr w9, [x10]\n"
    "  cbz w9, .Lno_pending_pop\n"
    "  add x15, x15, x9\n"
    "  str wzr, [x10]\n"
    ".Lno_pending_pop:\n"

    // C stack frame:
    //   [sp, #0..#64):    DartRegs (x0, x15, x21, x22, x26, x27, x28, x29)
    //   [sp, #64..#144):  HotSwapCall
    //   [sp, #144..#320): x0..x18, x30, x29, nzcv
    //   [sp, #320..#832): q0..q31
    "  sub sp, sp, #864\n"
    "  stp x0, x1, [sp, #144]\n"
    "  stp x2, x3, [sp, #160]\n"
    "  stp x4, x5, [sp, #176]\n"
    "  stp x6, x7, [sp, #192]\n"
    "  stp x8, x9, [sp, #208]\n"
    "  stp x10, x11, [sp, #224]\n"
    "  stp x12, x13, [sp, #240]\n"
    "  stp x14, x15, [sp, #256]\n"
    "  stp x16, x17, [sp, #272]\n"
    "  stp x18, x30, [sp, #288]\n"
    "  mrs x9, nzcv\n"
    "  stp x29, x9, [sp, #304]\n"
    "  stp q0, q1, [sp, #320]\n"
    "  stp q2, q3, [sp, #352]\n"
    "  stp q4, q5, [sp, #384]\n"
    "  stp q6, q7, [sp, #416]\n"
    "  stp q8, q9, [sp, #448]\n"
    "  stp q10, q11, [sp, #480]\n"
    "  stp q12, q13, [sp, #512]\n"
    "  stp q14, q15, [sp, #544]\n"
    "  stp q16, q17, [sp, #576]\n"
    "  stp q18, q19, [sp, #608]\n"
    "  stp q20, q21, [sp, #640]\n"
    "  stp q22, q23, [sp, #672]\n"
    "  stp q24, q25, [sp, #704]\n"
    "  stp q26, q27, [sp, #736]\n"
    "  stp q28, q29, [sp, #768]\n"
    "  stp q30, q31, [sp, #800]\n"

    "  stp x0, x15, [sp, #0]\n"
    "  stp x21, x22, [sp, #16]\n"
    "  stp x26, x27, [sp, #32]\n"
    "  stp x28, x29, [sp, #48]\n"

    "  mov x0, sp\n"
    "  add x1, sp, #64\n"
    "  bl kpad_orient_dispatch\n"

    "  ldp q0, q1, [sp, #320]\n"
    "  ldp q2, q3, [sp, #352]\n"
    "  ldp q4, q5, [sp, #384]\n"
    "  ldp q6, q7, [sp, #416]\n"
    "  ldp q8, q9, [sp, #448]\n"
    "  ldp q10, q11, [sp, #480]\n"
    "  ldp q12, q13, [sp, #512]\n"
    "  ldp q14, q15, [sp, #544]\n"
    "  ldp q16, q17, [sp, #576]\n"
    "  ldp q18, q19, [sp, #608]\n"
    "  ldp q20, q21, [sp, #640]\n"
    "  ldp q22, q23, [sp, #672]\n"
    "  ldp q24, q25, [sp, #704]\n"
    "  ldp q26, q27, [sp, #736]\n"
    "  ldp q28, q29, [sp, #768]\n"
    "  ldp q30, q31, [sp, #800]\n"
    "  ldp x29, x9, [sp, #304]\n"
    "  msr nzcv, x9\n"
    "  ldp x0, x1, [sp, #144]\n"
    "  ldp x2, x3, [sp, #160]\n"
    "  ldp x4, x5, [sp, #176]\n"
    "  ldp x6, x7, [sp, #192]\n"
    "  ldp x8, x9, [sp, #208]\n"
    "  ldp x10, x11, [sp, #224]\n"
    "  ldp x12, x13, [sp, #240]\n"
    "  ldp x14, x15, [sp, #256]\n"
    "  ldp x18, x30, [sp, #288]\n"

    "  ldr w9, [sp, #64]\n"      // action
    "  cbz w9, .Lsplit_restore_ret\n"
    "  cmp w9, #1\n"
    "  b.eq .Lsplit_fallback_reload\n"

    // action == 2: kHsCallDart
    "  ldr w10, [sp, #68]\n"     // pop_stack_bytes
    "  cbz w10, .Lcall_no_stack\n"
    "  sub x15, x15, #16\n"
    "  ldp x11, x12, [sp, #128]\n"// stack0, stack1
    "  stp x11, x12, [x15]\n"
    "  adrp x13, g_pending_pop_bytes\n"
    "  add x13, x13, :lo12:g_pending_pop_bytes\n"
    "  str w10, [x13]\n"
    ".Lcall_no_stack:\n"
    "  ldp x1, x2, [sp, #80]\n"
    "  ldp x3, x4, [sp, #96]\n"
    "  ldp x5, x6, [sp, #112]\n"
    "  ldr x16, [sp, #72]\n"     // target
    "  adrp x17, g_check_orient_ret_pc\n"
    "  add x17, x17, :lo12:g_check_orient_ret_pc\n"
    "  ldr x30, [x17]\n"
    "  add sp, sp, #864\n"
    "  br x16\n"

    ".Lsplit_fallback_reload:\n"
    "  ldp x1, x2, [sp, #80]\n"
    "  ldr x16, [sp, #72]\n"
    "  add sp, sp, #864\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  br x16\n"

    ".Lsplit_restore_ret:\n"
    "  add sp, sp, #864\n"
    ".Lsplit_normal_ret:\n"
    "  mov x0, x22\n"
    "  mov x15, x29\n"
    "  ldp x29, x30, [x15], #0x10\n"
    "  ret\n"

    // --- Pre-load orientation alignment hook (LauncherModelManager.loadData) ---
    ".p2align 4\n"
    ".global hc_load_data_entry\n"
    "hc_load_data_entry:\n"
    "  adrp x16, g_split_en\n"
    "  add x16, x16, :lo12:g_split_en\n"
    "  ldr w16, [x16]\n"
    "  cbz w16, .Lload_data_orig\n"
    "  sub sp, sp, #304\n"
    "  stp x0, x1, [sp, #0]\n"
    "  stp x2, x3, [sp, #16]\n"
    "  stp x4, x5, [sp, #32]\n"
    "  stp x6, x7, [sp, #48]\n"
    "  stp x8, x9, [sp, #64]\n"
    "  stp x10, x11, [sp, #80]\n"
    "  stp x12, x13, [sp, #96]\n"
    "  stp x14, x15, [sp, #112]\n"
    "  stp x16, x17, [sp, #128]\n"
    "  stp x18, x29, [sp, #144]\n"
    "  mrs x9, nzcv\n"
    "  stp x30, x9, [sp, #160]\n"
    "  stp q0, q1, [sp, #176]\n"
    "  stp q2, q3, [sp, #208]\n"
    "  stp q4, q5, [sp, #240]\n"
    "  stp q6, q7, [sp, #272]\n"
    "  mov x0, x26\n"
    "  mov x1, x28\n"
    "  bl kpad_pre_load_data\n"
    "  ldp q6, q7, [sp, #272]\n"
    "  ldp q4, q5, [sp, #240]\n"
    "  ldp q2, q3, [sp, #208]\n"
    "  ldp q0, q1, [sp, #176]\n"
    "  ldp x30, x9, [sp, #160]\n"
    "  msr nzcv, x9\n"
    "  ldp x18, x29, [sp, #144]\n"
    "  ldp x16, x17, [sp, #128]\n"
    "  ldp x14, x15, [sp, #112]\n"
    "  ldp x12, x13, [sp, #96]\n"
    "  ldp x10, x11, [sp, #80]\n"
    "  ldp x8, x9, [sp, #64]\n"
    "  ldp x6, x7, [sp, #48]\n"
    "  ldp x4, x5, [sp, #32]\n"
    "  ldp x2, x3, [sp, #16]\n"
    "  ldp x0, x1, [sp, #0]\n"
    "  add sp, sp, #304\n"
    ".Lload_data_orig:\n"
    "  adrp x16, g_load_data_orig\n"
    "  add x16, x16, :lo12:g_load_data_orig\n"
    "  ldr x16, [x16]\n"
    "  br x16\n"
    ".previous\n");

namespace {

// ---------------------------------------------------------------------------
// Supported com.miui.home Dart AOT profiles.
// ---------------------------------------------------------------------------
struct DartProfile {
    const char *name;
    uint32_t build_children_va;
    uint32_t indspace_va;
    uint32_t pad_rows_va;
    uint32_t phone_cols_va;
    uint32_t orient_reflow_va;
    uint32_t snap_va;
    uint32_t dock_grid_cfg_va;
    uint32_t toppad_va;
    uint32_t labelsz_h_va;
    uint32_t labelsz_c_va;
    uint32_t labelwt_va[3];
    uint32_t labelwt_stock[3][2];
    uint32_t labelwt_w500[3][2];
    uint32_t labelwt_w600[3][2];
    uint32_t labelff_stock[3][2];
    uint32_t labelff_misans[3][2];
    uint32_t check_orient_epilogue_va;
    uint32_t on_mode_change_va;
    uint32_t load_data_va;
    uint32_t static_model_mgr_off;
    uint32_t static_state_mgr_off;
    uint32_t static_grid_ctrl_off;
    uint32_t launcher_check_db_orient_va;
    uint32_t launcher_check_db_orient_call_va;
    uint32_t static_ws_ctrl_off;
    uint32_t static_model_proc_off;
    uint32_t ws_gen_empty_screen_va;
    uint32_t ws_add_screen_va;
    uint32_t ws_reorder_screens_va;
    uint32_t ws_bind_screen_removed_va;
    uint32_t rxlist_add_va;
    uint32_t rx_refresh_va;
    uint32_t cell_update_occupied_va;
    uint32_t proc_rebuild_region_va;
    uint32_t dock_iconh_va;
    uint32_t calc_hmargin_va;
    uint32_t calc_minh_va;
};

constexpr uint32_t kToppadWords[4] = {0xf85f03a4u, 0xb843b082u, 0x8b1c8042u, 0xfc40f040u};
constexpr uint32_t kLabelszHWords[4] = {0xf85e03a2u, 0x93417c50u, 0x1e620203u, 0x1e620860u};
constexpr uint32_t kLabelszCWords[4] = {0x93417c10u, 0x1e620201u, 0x1e600822u, 0x4ea21c40u};
constexpr uint32_t kOrientReflowWords[5] = {
    0xb50000a0u,  // cbnz x0, +0x14
    0xf840f020u,  // ldur x0, [x1, #0xf]
    0xb5000060u,  // cbnz x0, +0x0c
    0xaa0103e2u,  // mov  x2, x1
    0x140000c6u,  // b    +0x318 (update lastCellCountX/Y and return true)
};
constexpr uint32_t kOrientReflowSkipBranch = 0x14000003u;  // b +0x0c -> mov x2, x1; b tail
// ShortcutConfigManager.initConfig, the icon size read that is snapshotted:
//   ldur w1, [x0, #0x6b] ; add x1, x1, x28, lsl #32 ; ldur d0, [x1, #0x17]
//   stur d0, [x29, #-0x58]        <- 16 bytes replaced by the hc_snap_entry jump
//   ldur d1, [x0, #0x2b]          <- resume (signature only)
constexpr uint32_t kSnapWords[5] = {0xb846b001u, 0x8b1c8021u, 0xfc417020u, 0xfc1a83a0u,
                                    0xfc42b001u};
constexpr uint32_t kDockGridCfgSig[5] = {0xb846b001u, 0x8b1c8021u, 0xfc417020u, 0x6e211c21u,
                                         0x1e612000u};
constexpr uint32_t kCheckOrientEpilogueWords[4] = {0xaa1603e0u, 0xaa1d03efu, 0xa8c179fdu,
                                                   0xd65f03c0u};
constexpr uint32_t kRetInsn = 0xD65F03C0u;
constexpr uint32_t kDockIconHWords[4] = {0x91408771u, 0xfd43fe22u, 0x1e620820u, 0xaa1d03efu};
constexpr uint32_t kCalcHMarginWords[4] = {0x91406f71u, 0xfd419e22u, 0x1e623803u, 0x6e201c00u};
constexpr uint32_t kCalcMinHWords[4] = {0xf85f03a0u, 0xfc40f001u, 0xfc5d03a2u, 0x1e620824u};
constexpr uint32_t kLauncherCheckDbOrientWords[4] = {0xa9ba7bfdu, 0xa9016ffcu, 0xa90267fau,
                                                       0xa9035ff8u};

const DartProfile kDartProfiles[] = {
    {
        "8.01.02.8604/9259",
        0x14df160u,
        0x14eca74u,
        0x1b999ccu,
        0x1b9b0d4u,
        0x918194u,
        0xd0f4d0u,
        0x9e32dcu,
        0x14106d8u,
        0xa8ca18u,
        0xa9836cu,
        {0x145d338u, 0x148750cu, 0x149e308u},
        {{0x91407362u, 0xf9461042u}, {0x91407361u, 0xf9461021u}, {0x91407362u, 0xf9461042u}},
        {{0x91408f62u, 0xf9438442u}, {0x91408f61u, 0xf9438421u}, {0x91408f62u, 0xf9438442u}},
        {{0x91408f62u, 0xf9438842u}, {0x91408f61u, 0xf9438821u}, {0x91408f62u, 0xf9438842u}},
        {{0x9141d362u, 0xf947c042u}, {0x9141d361u, 0xf947c021u}, {0x9141d362u, 0xf947c042u}},
        {{0x9141d362u, 0xf947c042u}, {0x9141d361u, 0xf947c021u}, {0x9141d362u, 0xf947c042u}},
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u,
    },
    {
        "8.01.03.308",
        0x15d17a0u,
        0x15df7d4u,
        0x1cabd34u,
        0x1cad43cu,
        0xa7bb2cu,
        0xdd19f4u,
        0x9da2ecu,
        0x14f7990u,
        0xaebf60u,
        0xaf9b5cu,
        {0x154f970u, 0x1579180u, 0x1590af0u},
        {{0x91404764u, 0xf9458c84u}, {0x91404761u, 0xf9458c21u}, {0x91404764u, 0xf9458c84u}},
        {{0x91406764u, 0xf9416484u}, {0x91406761u, 0xf9416421u}, {0x91406764u, 0xf9416484u}},
        {{0x91406764u, 0xf9416884u}, {0x91406761u, 0xf9416821u}, {0x91406764u, 0xf9416884u}},
        {{0x9141e364u, 0xf945b884u}, {0x9141e361u, 0xf945b821u}, {0x9141e364u, 0xf945b884u}},
        {{0x91421364u, 0xf9430c84u}, {0x91421361u, 0xf9430c21u}, {0x91421364u, 0xf9430c84u}},
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
        0xa88fa0u, 0xa88c9cu, 0xa88d30u,
    },
    {
        "8.01.03.311",
        0x15d0180u,
        0x15de1b4u,
        0x1caa26cu,
        0x1cab974u,
        0xa7bad0u,
        0xdd13d0u,
        0x9da2dcu,
        0x14f6e0cu,
        0xaebee8u,
        0xaf9ae4u,
        {0x154e350u, 0x1577b60u, 0x158f4d0u},
        {{0x91404764u, 0xf9458c84u}, {0x91404761u, 0xf9458c21u}, {0x91404764u, 0xf9458c84u}},
        {{0x91406764u, 0xf9416484u}, {0x91406761u, 0xf9416421u}, {0x91406764u, 0xf9416484u}},
        {{0x91406764u, 0xf9416884u}, {0x91406761u, 0xf9416821u}, {0x91406764u, 0xf9416884u}},
        {{0x9141e364u, 0xf9456084u}, {0x9141e361u, 0xf9456021u}, {0x9141e364u, 0xf9456084u}},
        {{0x91421364u, 0xf942b484u}, {0x91421361u, 0xf942b421u}, {0x91421364u, 0xf942b484u}},
        0xa7b330u,
        0x1a0cdc0u,
        0x1a0d598u,
        0x2680u,
        0x2688u,
        0x2898u,
        0x9699f0u,
        0x7ebc08u,
        0x2a98u,
        0x3490u,
        0x94a1f8u,
        0x94982cu,
        0x953638u,
        0x947f14u,
        0xba8c08u,
        0x8d89fcu,
        0x9dc51cu,
        0xad4becu,
        0xa88f44u,
        0xa88c40u,
        0xa88cd4u,
    },
};

const DartProfile *g_active_profile = nullptr;
ResolvedProfile g_resolved{};
char g_profile_name[64] = "none";
uintptr_t g_hooks_base = 0;
size_t g_max_exec_va = 0;

int g_indspace_en = 0;
uint64_t g_indspace_bits = 0;
unsigned long long g_indspace_patches = 0;

int g_hidearrow_en = 1;
unsigned long long g_hidearrow_patches = 0;

int g_hidegesture_en = 1;
unsigned long long g_hidegesture_hits = 0;
unsigned long long g_hidegesture_applied = 0;
bool g_hidegesture_installed = false;

int g_dockradius_en = 0;
int g_dockedge_en = 0;
uint64_t g_dockradius_bits = 0;
unsigned long long g_dockradius_patches = 0;

int g_dotsize_en = 0;
uint64_t g_dotsize_bits = 0;
unsigned long long g_dotsize_patches = 0;

int g_labelwt_weight = 600;
unsigned long long g_labelwt_patches = 0;
unsigned long long g_labelff_patches = 0;

int g_orient_noreflow_en = 0;
unsigned long long g_orient_noreflow_patches = 0;
unsigned long long g_db_noreflow_patches = 0;
unsigned long long g_rowcol_patches = 0;

struct ImageBaseCtx {
    uintptr_t bases[4];
    size_t min_exec_va[4];
    size_t max_exec_va[4];
    int count;
};

int find_libapp_cb(struct dl_phdr_info *info, size_t, void *data) {
    ImageBaseCtx *ctx = static_cast<ImageBaseCtx *>(data);
    const char *name = info->dlpi_name ? info->dlpi_name : "";
    if (!name[0] || !strstr(name, "libapp.so") || strstr(name, "libapp_launcher.so")) return 0;
    if (ctx->count < 4) {
        ctx->bases[ctx->count] = static_cast<uintptr_t>(info->dlpi_addr);
        size_t min_va = SIZE_MAX;
        size_t max_va = 0;
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr) &ph = info->dlpi_phdr[i];
            if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X)) {
                size_t start = static_cast<size_t>(ph.p_vaddr);
                size_t end = static_cast<size_t>(ph.p_vaddr + ph.p_memsz);
                if (start < min_va) min_va = start;
                if (end > max_va) max_va = end;
            }
        }
        ctx->min_exec_va[ctx->count] = (min_va == SIZE_MAX) ? 0 : min_va;
        ctx->max_exec_va[ctx->count] = max_va;
        ++ctx->count;
    }
    return 0;
}

int find_libapp_launcher_cb(struct dl_phdr_info *info, size_t, void *data) {
    ImageBaseCtx *ctx = static_cast<ImageBaseCtx *>(data);
    const char *name = info->dlpi_name ? info->dlpi_name : "";
    if (!name[0] || !strstr(name, "libapp_launcher.so")) return 0;
    if (ctx->count < 4) {
        ctx->bases[ctx->count] = static_cast<uintptr_t>(info->dlpi_addr);
        size_t min_va = SIZE_MAX;
        size_t max_va = 0;
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr) &ph = info->dlpi_phdr[i];
            if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X)) {
                size_t start = static_cast<size_t>(ph.p_vaddr);
                size_t end = static_cast<size_t>(ph.p_vaddr + ph.p_memsz);
                if (start < min_va) min_va = start;
                if (end > max_va) max_va = end;
            }
        }
        ctx->min_exec_va[ctx->count] = (min_va == SIZE_MAX) ? 0 : min_va;
        ctx->max_exec_va[ctx->count] = max_va;
        ++ctx->count;
    }
    return 0;
}

bool match_words(const uint32_t *actual, const uint32_t *expected, size_t count) {
    return memcmp(actual, expected, count * sizeof(uint32_t)) == 0;
}

constexpr uint32_t kVaCacheMagic = 0x4B504144u; // "KPAD"
constexpr uint32_t kVaCacheVersion = 8u;

struct VaCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t exec_size;
    uint64_t head_hash;
    uint64_t mid_hash;
    uint64_t tail_hash;
    ResolvedProfile profile;
};

uint64_t fnv1a_64(const uint8_t *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

void compute_exec_hashes(const uint8_t *exec_ptr, size_t exec_size, uint64_t *h_head,
                         uint64_t *h_mid, uint64_t *h_tail) {
    const size_t slice = exec_size < 4096 ? exec_size : 4096;
    const size_t mid_off = exec_size > slice ? (exec_size - slice) / 2 : 0;
    const size_t tail_off = exec_size > slice ? (exec_size - slice) : 0;
    *h_head = fnv1a_64(exec_ptr, slice);
    *h_mid = fnv1a_64(exec_ptr + mid_off, slice);
    *h_tail = fnv1a_64(exec_ptr + tail_off, slice);
}

bool load_va_cache(const uint8_t *exec_ptr, size_t exec_size, ResolvedProfile *out) {
    FILE *fp = fopen("/data/user_de/0/com.miui.home/files/kpad_va_cache.bin", "rbe");
    if (!fp) return false;
    VaCacheHeader hdr{};
    bool ok = fread(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr);
    fclose(fp);
    if (!ok || hdr.magic != kVaCacheMagic || hdr.version != kVaCacheVersion) return false;
    if (hdr.exec_size != exec_size) return false;
    uint64_t h0 = 0, h1 = 0, h2 = 0;
    compute_exec_hashes(exec_ptr, exec_size, &h0, &h1, &h2);
    if (hdr.head_hash != h0 || hdr.mid_hash != h1 || hdr.tail_hash != h2) return false;
    *out = hdr.profile;
    return out->build_children_va != 0 && out->toppad_va != 0 && out->snap_va != 0;
}

void save_va_cache(const uint8_t *exec_ptr, size_t exec_size, const ResolvedProfile &prof) {
    mkdir("/data/user_de/0/com.miui.home/files", 0700);
    const char *tmp = "/data/user_de/0/com.miui.home/files/kpad_va_cache.bin.tmp";
    const char *dst = "/data/user_de/0/com.miui.home/files/kpad_va_cache.bin";
    FILE *fp = fopen(tmp, "wbe");
    if (!fp) return;
    VaCacheHeader hdr{};
    hdr.magic = kVaCacheMagic;
    hdr.version = kVaCacheVersion;
    hdr.exec_size = exec_size;
    compute_exec_hashes(exec_ptr, exec_size, &hdr.head_hash, &hdr.mid_hash, &hdr.tail_hash);
    hdr.profile = prof;
    bool ok = fwrite(&hdr, 1, sizeof(hdr), fp) == sizeof(hdr) && fflush(fp) == 0;
    fclose(fp);
    if (ok) rename(tmp, dst);
    else remove(tmp);
}

void populate_resolved_from_static(const DartProfile &p, ResolvedProfile *out) {
    out->build_children_va = p.build_children_va;
    out->indspace_va = p.indspace_va;
    out->pad_rows_va = p.pad_rows_va;
    out->pad_port_cols_va = p.pad_rows_va ? (p.pad_rows_va - 0x08u) : 0u;
    out->phone_cols_va = p.phone_cols_va;
    out->orient_reflow_va = p.orient_reflow_va;
    out->snap_va = p.snap_va;
    out->dock_grid_cfg_va = p.dock_grid_cfg_va;
    out->toppad_va = p.toppad_va;
    out->labelsz_h_va = p.labelsz_h_va;
    out->labelsz_c_va = p.labelsz_c_va;
    out->check_orient_epilogue_va = p.check_orient_epilogue_va;
    out->on_mode_change_va = p.on_mode_change_va;
    out->load_data_va = p.load_data_va;
    out->static_model_mgr_off = p.static_model_mgr_off;
    out->static_state_mgr_off = p.static_state_mgr_off;
    out->static_grid_ctrl_off = p.static_grid_ctrl_off;
    out->static_ws_ctrl_off = p.static_ws_ctrl_off;
    out->static_model_proc_off = p.static_model_proc_off;
    out->ws_gen_empty_screen_va = p.ws_gen_empty_screen_va;
    out->ws_add_screen_va = p.ws_add_screen_va;
    out->ws_reorder_screens_va = p.ws_reorder_screens_va;
    out->ws_bind_screen_removed_va = p.ws_bind_screen_removed_va;
    out->rxlist_add_va = p.rxlist_add_va;
    out->rx_refresh_va = p.rx_refresh_va;
    out->cell_update_occupied_va = p.cell_update_occupied_va;
    out->proc_rebuild_region_va = p.proc_rebuild_region_va;
    out->dock_iconh_va = p.dock_iconh_va;
    out->calc_hmargin_va = p.calc_hmargin_va;
    out->calc_minh_va = p.calc_minh_va;
    out->launcher_check_db_orient_va = p.launcher_check_db_orient_va;
    out->launcher_check_db_orient_call_va = p.launcher_check_db_orient_call_va;
}

void encode_pp_load(uint8_t reg, uint32_t byte_off, uint32_t out_words[2]) {
    const uint32_t hi = (byte_off >> 12) & 0xFFFu;
    const uint32_t lo = (byte_off & 0xFFFu) >> 3;
    const uint32_t r = static_cast<uint32_t>(reg) & 31u;
    out_words[0] = 0x91400360u | (hi << 10) | r;              // add xR, x27, #hi, lsl #12
    out_words[1] = 0xF9400000u | (lo << 10) | (r << 5) | r;   // ldr xR, [xR, #lo*8]
}

const DartProfile *match_dart_profile(uintptr_t base, size_t max_exec_va) {
    for (const DartProfile &p : kDartProfiles) {
        if (max_exec_va < p.build_children_va + 16 || max_exec_va < p.indspace_va + 4 ||
            max_exec_va < p.pad_rows_va + 4 || max_exec_va < p.phone_cols_va + 4 ||
            max_exec_va < p.orient_reflow_va + 20 || max_exec_va < p.toppad_va + 16 ||
            max_exec_va < p.labelsz_h_va + 16 || max_exec_va < p.labelsz_c_va + 16 ||
            max_exec_va < p.labelwt_va[0] + 20 || max_exec_va < p.labelwt_va[1] + 20 ||
            max_exec_va < p.labelwt_va[2] + 20) {
            continue;
        }
        const uint32_t *lw0 = reinterpret_cast<const uint32_t *>(base + p.labelwt_va[0]);
        if (!(match_words(lw0, p.labelwt_stock[0], 2) ||
              match_words(lw0, p.labelwt_w500[0], 2) ||
              match_words(lw0, p.labelwt_w600[0], 2))) {
            continue;
        }
        const uint32_t *bc = reinterpret_cast<const uint32_t *>(base + p.build_children_va);
        if (bc[0] != kDartPrologueWord && !(bc[0] == 0x58000050u && bc[1] == 0xD61F0200u)) {
            continue;
        }
        const uint32_t ind = *reinterpret_cast<const uint32_t *>(base + p.indspace_va);
        if (ind != 0xfc47f000u && (ind & 0xffe003ffu) != 0x1e600000u) continue;
        const uint32_t pr = *reinterpret_cast<const uint32_t *>(base + p.pad_rows_va);
        if (pr != 0xd2800082u && pr != 0xd28000a2u) continue;
        const uint32_t pc = *reinterpret_cast<const uint32_t *>(base + p.phone_cols_va);
        if (pc != 0xd2800082u && pc != 0xd28000c2u) continue;
        if (!match_words(reinterpret_cast<const uint32_t *>(base + p.toppad_va), kToppadWords, 4)) {
            continue;
        }
        if (!match_words(reinterpret_cast<const uint32_t *>(base + p.labelsz_h_va), kLabelszHWords, 4)) {
            continue;
        }
        if (!match_words(reinterpret_cast<const uint32_t *>(base + p.labelsz_c_va), kLabelszCWords, 4)) {
            continue;
        }
        const uint32_t *orw = reinterpret_cast<const uint32_t *>(base + p.orient_reflow_va);
        if ((orw[0] != kOrientReflowWords[0] && orw[0] != kOrientReflowSkipBranch) ||
            !match_words(orw + 1, kOrientReflowWords + 1, 4)) {
            continue;
        }
        return &p;
    }
    return nullptr;
}

bool install_toppad_splice(uintptr_t base) {
    if (!g_resolved.toppad_va) return false;
    if (g_toppad_resume) return true;
    uint32_t *site = reinterpret_cast<uint32_t *>(base + g_resolved.toppad_va);
    if (!match_words(site, kToppadWords, 4)) {
        logf("toppad: image mismatch at %p", site);
        return false;
    }
    g_toppad_resume = reinterpret_cast<uintptr_t>(site) + 16;
    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(hc_toppad_entry);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        g_toppad_resume = 0;
        logf("toppad: write failed at %p", site);
        return false;
    }
    logf("toppad: splice installed site=%p resume=%p", site,
         reinterpret_cast<void *>(g_toppad_resume));
    return true;
}

// Optional splice: a launcher build whose initConfig differs here keeps the
// stock icon size and the module stays otherwise fully functional.
bool install_snap_splice(uintptr_t base) {
    if (!g_resolved.snap_va) return false;
    if (g_snap_resume) return true;
    const uint32_t va = g_resolved.snap_va;
    if (va + sizeof(kSnapWords) > g_max_exec_va) {
        logf("snap: site %#x outside executable segment", va);
        return false;
    }
    uint32_t *site = reinterpret_cast<uint32_t *>(base + va);
    if (!match_words(site, kSnapWords, 5)) {
        logf("snap: image mismatch at %p (icon size stays stock)", site);
        return false;
    }
    g_snap_resume = reinterpret_cast<uintptr_t>(site) + 16;
    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(hc_snap_entry);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        g_snap_resume = 0;
        logf("snap: write failed at %p", site);
        return false;
    }
    logf("snap: splice installed site=%p resume=%p", site,
         reinterpret_cast<void *>(g_snap_resume));
    return true;
}

bool patch_return_splice(uintptr_t base, uint32_t va, const uint32_t words[4],
                         void *entry, const char *tag) {
    uint32_t *site = reinterpret_cast<uint32_t *>(base + va);
    if (site[0] == 0x58000050u && site[1] == 0xD61F0200u) return true;
    if (!match_words(site, words, 4)) {
        logf("%s: image mismatch at %p", tag, site);
        return false;
    }
    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(entry);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        logf("%s: write failed at %p", tag, site);
        return false;
    }
    return true;
}

bool install_labelsz_splices(uintptr_t base) {
    if (!g_resolved.labelsz_h_va || !g_resolved.labelsz_c_va) return false;
    return patch_return_splice(base, g_resolved.labelsz_h_va, kLabelszHWords,
                               reinterpret_cast<void *>(hc_labelsz_h_entry), "labelsz_h") &&
           patch_return_splice(base, g_resolved.labelsz_c_va, kLabelszCWords,
                               reinterpret_cast<void *>(hc_labelsz_c_entry), "labelsz_c");
}

bool install_labelwt_patches(uintptr_t base) {
    if (g_labelwt_weight <= 0) return false;
    const bool use_w500 = (g_labelwt_weight == 500);
    const uint32_t want_wt_off = use_w500 ? g_resolved.w500_pool_off : g_resolved.w600_pool_off;
    if (g_resolved.label_site_count > 0 && want_wt_off) {
        int ok_wt = 0;
        int ok_ff = 0;
        for (int32_t i = 0; i < g_resolved.label_site_count; ++i) {
            const LabelSite &s = g_resolved.label_sites[i];
            if (s.wt_va && s.wt_va + 8 <= g_max_exec_va) {
                uint32_t insns[2];
                encode_pp_load(s.wt_reg, want_wt_off, insns);
                uint32_t *site = reinterpret_cast<uint32_t *>(base + s.wt_va);
                if (match_words(site, insns, 2)) {
                    ++ok_wt;
                } else if (clone_page_write(reinterpret_cast<uintptr_t>(site), insns, sizeof(insns))) {
                    ++ok_wt;
                    ++g_labelwt_patches;
                }
            }
            if (!use_w500 && g_resolved.misans_pool_off && s.ff_va && s.ff_va + 8 <= g_max_exec_va) {
                uint32_t insns[2];
                encode_pp_load(s.ff_reg, g_resolved.misans_pool_off, insns);
                uint32_t *ff_site = reinterpret_cast<uint32_t *>(base + s.ff_va);
                if (match_words(ff_site, insns, 2)) {
                    ++ok_ff;
                } else if (clone_page_write(reinterpret_cast<uintptr_t>(ff_site), insns, sizeof(insns))) {
                    ++ok_ff;
                    ++g_labelff_patches;
                }
            }
        }
        return ok_wt == g_resolved.label_site_count &&
               (use_w500 || !g_resolved.misans_pool_off || ok_ff == g_resolved.label_site_count);
    }
    if (!g_active_profile) return false;
    int ok_wt = 0;
    int ok_ff = 0;
    for (int i = 0; i < 3; ++i) {
        uint32_t *site = reinterpret_cast<uint32_t *>(base + g_active_profile->labelwt_va[i]);
        const uint32_t *stock = g_active_profile->labelwt_stock[i];
        const uint32_t *target =
            use_w500 ? g_active_profile->labelwt_w500[i] : g_active_profile->labelwt_w600[i];
        if (match_words(site, target, 2)) {
            ++ok_wt;
        } else if (match_words(site, stock, 2)) {
            if (clone_page_write(reinterpret_cast<uintptr_t>(site), target, 8)) {
                ++ok_wt;
                ++g_labelwt_patches;
            }
        }
        if (!use_w500) {
            uint32_t *ff_site =
                reinterpret_cast<uint32_t *>(base + g_active_profile->labelwt_va[i] + 12);
            const uint32_t *ff_stock = g_active_profile->labelff_stock[i];
            const uint32_t *ff_semi = g_active_profile->labelff_misans[i];
            if (match_words(ff_site, ff_semi, 2)) {
                ++ok_ff;
            } else if (match_words(ff_site, ff_stock, 2)) {
                if (clone_page_write(reinterpret_cast<uintptr_t>(ff_site), ff_semi, 8)) {
                    ++ok_ff;
                    ++g_labelff_patches;
                }
            }
        }
    }
    return ok_wt == 3 && (use_w500 || ok_ff == 3);
}

bool install_orient_noreflow_patch(uintptr_t base) {
    if (!g_resolved.orient_reflow_va) return false;
    uint32_t *p = reinterpret_cast<uint32_t *>(base + g_resolved.orient_reflow_va);
    if (*p == kOrientReflowSkipBranch) return true;
    if (!match_words(p, kOrientReflowWords, 5)) {
        logf("orient_noreflow: unexpected at %p", p);
        return false;
    }
    const uint32_t want = kOrientReflowSkipBranch;
    if (!clone_page_write(reinterpret_cast<uintptr_t>(p), &want, sizeof(want))) {
        logf("orient_noreflow: write failed at %p", p);
        return false;
    }
    ++g_orient_noreflow_patches;
    logf("orient_noreflow: patched %#x (%#x -> %#x)", g_resolved.orient_reflow_va,
         kOrientReflowWords[0], want);
    return true;
}

void install_rowcol_patches(uintptr_t base) {
    if (!g_rows_en || !g_resolved.pad_rows_va || !g_resolved.phone_cols_va) return;
    const bool want_five_rows = g_rows_val >= 5;
    const bool want_five_pcols = g_p_cols_val == 5;
    struct Site {
        uint32_t va;
        uint32_t stock;
        uint32_t patched;
        bool enable;
        const char *name;
    };
    const Site sites[] = {
        {g_resolved.pad_rows_va, 0xd2800082u, 0xd28000a2u, want_five_rows, "pad rows 4->5"},
        {g_resolved.pad_port_cols_va, 0xd2800080u, 0xd28000a0u, want_five_pcols, "pad port cols 4->5"},
        {g_resolved.phone_cols_va, 0xd2800082u, 0xd28000c2u, want_five_rows, "phone cols 4->6"},
    };
    for (const Site &s : sites) {
        if (!s.va) continue;
        uint32_t *p = reinterpret_cast<uint32_t *>(base + s.va);
        const uint32_t want = s.enable ? s.patched : s.stock;
        if (*p == want) continue;
        if (*p != s.stock && *p != s.patched) {
            logf("rowcol %s: unexpected %#x at %#x", s.name, *p, s.va);
            continue;
        }
        if (clone_page_write(reinterpret_cast<uintptr_t>(p), &want, sizeof(want))) {
            ++g_rowcol_patches;
            logf("rowcol: %s (word %#x)", s.name, want);
        }
    }
}

void install_dockicon_patches(uintptr_t base, size_t min_exec_va, size_t max_exec_va) {
    if (!g_resolved.dock_grid_cfg_va || (!g_dockicon_en && !g_p_dockicon_en)) return;
    const uint32_t dgc_va = g_resolved.dock_grid_cfg_va;
    if (dgc_va + 0x70 > max_exec_va) {
        logf("dockicon: dgc_va %#x outside executable segment", dgc_va);
        return;
    }
    if (*reinterpret_cast<const uint32_t *>(base + dgc_va) != kDartPrologueWord ||
        !match_words(reinterpret_cast<const uint32_t *>(base + dgc_va + 0x58),
                     kDockGridCfgSig, 5)) {
        logf("dockicon: _dockGridConfig mismatch at %#x", dgc_va);
        return;
    }
    const size_t tramp_va = (max_exec_va + 15u) & ~size_t(15u);
    const size_t page_end = (max_exec_va + 0xFFFu) & ~size_t(0xFFFu);
    if (tramp_va + 32u > page_end) {
        logf("dockicon: insufficient RX tail slack (%#zx > %#zx)", tramp_va + 32u, page_end);
        return;
    }
    uint8_t tramp[32] = {};
    uint32_t *tw = reinterpret_cast<uint32_t *>(tramp);
    tw[0] = 0x58000050u; // ldr x16, #8
    tw[1] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(tramp + 8) = reinterpret_cast<uint64_t>(hc_dock_d0_entry);
    tw[4] = 0x58000050u; // ldr x16, #8
    tw[5] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(tramp + 24) = reinterpret_cast<uint64_t>(hc_dock_d1_entry);
    if (!clone_page_write(base + tramp_va, tramp, sizeof(tramp))) {
        logf("dockicon: tramp write failed at %#zx", tramp_va);
        return;
    }

    size_t patched = 0;
    if (g_resolved.dock_extras_scanned) {
        for (uint8_t i = 0; i < g_resolved.dockicon_count; ++i) {
            const size_t va = g_resolved.dockicon_vas[i];
            if (va < min_exec_va || va + 16u > max_exec_va) continue;
            const uint32_t w3 = *reinterpret_cast<const uint32_t *>(base + va + 12);
            if (*reinterpret_cast<const uint32_t *>(base + va + 4) != 0xb846b001u ||
                *reinterpret_cast<const uint32_t *>(base + va + 8) != 0x8b1c8021u) {
                continue;
            }
            if (w3 != 0xfc417020u && w3 != 0xfc417021u) continue;
            const size_t dst = g_resolved.dockicon_is_d1[i] ? (tramp_va + 16u) : tramp_va;
            const int64_t delta = (static_cast<int64_t>(dst) - static_cast<int64_t>(va + 12)) >> 2;
            if (delta < -(1LL << 25) || delta >= (1LL << 25)) continue;
            const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
            if (clone_page_write(base + va + 12, &bl, sizeof(bl))) {
                ++patched;
            }
        }
    } else {
        const size_t scan_lo = (min_exec_va > 0x800000u) ? min_exec_va : 0x800000u;
        for (size_t va = scan_lo; va + 16u <= max_exec_va; va += 4u) {
            const uint32_t w0 = *reinterpret_cast<const uint32_t *>(base + va);
            if ((w0 & 0xFC000000u) != 0x94000000u) continue;
            const int64_t rel_call = static_cast<int64_t>(static_cast<int32_t>(w0 << 6) >> 6) * 4;
            if (static_cast<int64_t>(va) + rel_call != static_cast<int64_t>(dgc_va)) continue;
            if (*reinterpret_cast<const uint32_t *>(base + va + 4) != 0xb846b001u ||
                *reinterpret_cast<const uint32_t *>(base + va + 8) != 0x8b1c8021u) {
                continue;
            }
            const uint32_t w3 = *reinterpret_cast<const uint32_t *>(base + va + 12);
            size_t dst = 0;
            if (w3 == 0xfc417020u) dst = tramp_va;
            else if (w3 == 0xfc417021u) dst = tramp_va + 16u;
            else continue;

            const int64_t delta = (static_cast<int64_t>(dst) - static_cast<int64_t>(va + 12)) >> 2;
            if (delta < -(1LL << 25) || delta >= (1LL << 25)) continue;
            const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
            if (clone_page_write(base + va + 12, &bl, sizeof(bl))) {
                ++patched;
            }
        }
    }
    g_dockicon_sites += patched;
    logf("dockicon: patched %zu sites via tramp %#zx", patched, tramp_va);
}

bool install_one_pdock(uintptr_t base, uint32_t va, const uint32_t words[4], void *entry,
                       uintptr_t *resume, const char *tag) {
    if (!va) return false;
    if (*resume) return true;
    if (va + 16 > g_max_exec_va) {
        logf("%s: site %#x outside executable segment", tag, va);
        return false;
    }
    uint32_t *site = reinterpret_cast<uint32_t *>(base + va);
    if (!match_words(site, words, 4)) {
        logf("%s: image mismatch at %p", tag, site);
        return false;
    }
    *resume = reinterpret_cast<uintptr_t>(site) + 16;
    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(entry);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        *resume = 0;
        logf("%s: write failed at %p", tag, site);
        return false;
    }
    logf("%s: splice installed site=%p", tag, site);
    return true;
}

bool install_one_pdock_pool(uintptr_t base, uint32_t va, uint32_t w2, uint32_t w3, void *entry,
                            uintptr_t *resume, uint32_t *pool_off_out, const char *tag) {
    if (!va) return false;
    if (*resume) return true;
    if (va + 16 > g_max_exec_va) {
        logf("%s: site %#x outside executable segment", tag, va);
        return false;
    }
    uint32_t *site = reinterpret_cast<uint32_t *>(base + va);
    if ((site[0] & 0xFFC003FFu) != 0x91400371u || // add x17, x27, #P, lsl #12
        (site[1] & 0xFFC003FFu) != 0xfd400222u || // ldr d2, [x17, #O]
        site[2] != w2 || site[3] != w3) {
        logf("%s: image mismatch at %p (%#x %#x %#x %#x)", tag, site,
             site[0], site[1], site[2], site[3]);
        return false;
    }
    const uint32_t hi = (site[0] >> 10) & 0xFFFu;
    const uint32_t lo = (site[1] >> 10) & 0xFFFu;
    *pool_off_out = (hi << 12) + (lo << 3);
    *resume = reinterpret_cast<uintptr_t>(site) + 16;
    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(entry);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        *resume = 0;
        *pool_off_out = 0;
        logf("%s: write failed at %p", tag, site);
        return false;
    }
    logf("%s: splice installed site=%p pool=%#x", tag, site, *pool_off_out);
    return true;
}

void install_dockheight_scale_patches(uintptr_t base, uintptr_t min_va, uintptr_t max_va) {
    if ((!g_l_dockh_splice_en && !g_p_dockh_splice_en) || !g_resolved.dock_iconh_va || min_va >= max_va) return;
    const uint32_t *hdr = reinterpret_cast<const uint32_t *>(base + g_resolved.dock_iconh_va);
    const uint32_t pool_w0 = hdr[0];
    const uint32_t pool_w1 = hdr[1];
    if ((pool_w0 & 0xFFC003FFu) != 0x91400371u || (pool_w1 & 0xFFC003FFu) != 0xfd400222u) return;

    g_dockh_scale_pool_off =
        (((pool_w0 >> 10) & 0xFFFu) << 12) + (((pool_w1 >> 10) & 0xFFFu) << 3);

    double l_scale = 0.0;
    if (g_l_dockh_splice_en) {
        double dockh = 95.5;
        memcpy(&dockh, &g_l_dockh_bits, sizeof(dockh));
        double dockicon = 60.5;
        if (g_dockicon_en) memcpy(&dockicon, &g_dockicon_bits, sizeof(dockicon));
        else if (g_icon_en) memcpy(&dockicon, &g_icon_bits, sizeof(dockicon));
        if (dockicon <= 0.0) dockicon = 60.5;
        l_scale = dockh / dockicon;
        if (l_scale > 0.5 && l_scale < 3.0) {
            memcpy(&g_dockh_scale_bits, &l_scale, sizeof(l_scale));
            g_dockh_scale_en = 1;
        }
    }

    double p_scale = 0.0;
    if (g_p_dockh_splice_en) {
        double pdockh = 78.0;
        memcpy(&pdockh, &g_p_dockh_bits, sizeof(pdockh));
        double pdockicon = 58.0;
        if (g_p_dockicon_en) memcpy(&pdockicon, &g_p_dockicon_bits, sizeof(pdockicon));
        else if (g_p_icon_en) memcpy(&pdockicon, &g_p_icon_bits, sizeof(pdockicon));
        if (pdockicon <= 0.0) pdockicon = 58.0;
        p_scale = pdockh / pdockicon;
        if (p_scale > 0.5 && p_scale < 3.0) {
            memcpy(&g_p_dockh_scale_bits, &p_scale, sizeof(p_scale));
            g_p_dockh_scale_en = 1;
        }
    }

    if (!g_dockh_scale_en && !g_p_dockh_scale_en) return;

    const size_t hs_tramp_va = ((max_va + 15u) & ~size_t(15u)) + 96u;
    const size_t page_end = (max_va + 0xFFFu) & ~size_t(0xFFFu);
    if (hs_tramp_va + 32u > page_end) {
        logf("dockh_scale: insufficient RX tail slack (%#zx > %#zx)", hs_tramp_va + 32u, page_end);
        return;
    }
    uint8_t tramp[32] = {};
    uint32_t *tw = reinterpret_cast<uint32_t *>(tramp);
    tw[0] = 0x58000050u; // ldr x16, #8
    tw[1] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(tramp + 8) = reinterpret_cast<uint64_t>(hc_dockh_scale_d1_entry);
    tw[4] = 0x58000050u; // ldr x16, #8
    tw[5] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(tramp + 24) = reinterpret_cast<uint64_t>(hc_dockh_scale_d2_entry);
    if (!clone_page_write(base + hs_tramp_va, tramp, sizeof(tramp))) {
        logf("dockh_scale: tramp write failed at %#zx", hs_tramp_va);
        return;
    }

    if (g_resolved.dock_extras_scanned) {
        for (uint8_t i = 0; i < g_resolved.dockh_scale_count; ++i) {
            const uintptr_t va = g_resolved.dockh_scale_vas[i];
            if (va < min_va + 12 || va + 12 > max_va) continue;
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[0] == pool_w0 &&
                (p[1] & 0xFFFFFFE0u) == (pool_w1 & 0xFFFFFFE0u) &&
                (p[2] & 0xFFE0FC00u) == 0x1e600800u &&
                p[-3] == 0xb846b001u &&
                p[-2] == 0x8b1c8021u &&
                (p[-1] & 0xFFFFFFE0u) == 0xfc417020u) {
                const uint32_t reg = p[1] & 31u;
                const size_t dst = (reg == 1u) ? hs_tramp_va : (reg == 2u) ? (hs_tramp_va + 16u) : 0u;
                if (!dst) continue;
                const int64_t delta = (static_cast<int64_t>(dst) - static_cast<int64_t>(va + 4)) >> 2;
                if (delta < -(1LL << 25) || delta >= (1LL << 25)) continue;
                const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
                if (p[1] != bl &&
                    clone_page_write(reinterpret_cast<uintptr_t>(p + 1), &bl, sizeof(bl))) {
                    ++g_dockh_scale_patches;
                }
            }
        }
    } else {
        for (uintptr_t va = min_va + 12; va + 12 <= max_va; va += 4) {
            if (va == g_resolved.dock_iconh_va) continue;
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[0] == pool_w0 &&
                (p[1] & 0xFFFFFFE0u) == (pool_w1 & 0xFFFFFFE0u) &&
                (p[2] & 0xFFE0FC00u) == 0x1e600800u &&
                p[-3] == 0xb846b001u &&
                p[-2] == 0x8b1c8021u &&
                (p[-1] & 0xFFFFFFE0u) == 0xfc417020u) {
                const uint32_t reg = p[1] & 31u;
                const size_t dst = (reg == 1u) ? hs_tramp_va : (reg == 2u) ? (hs_tramp_va + 16u) : 0u;
                if (!dst) continue;
                const int64_t delta = (static_cast<int64_t>(dst) - static_cast<int64_t>(va + 4)) >> 2;
                if (delta < -(1LL << 25) || delta >= (1LL << 25)) continue;
                const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
                if (p[1] != bl &&
                    clone_page_write(reinterpret_cast<uintptr_t>(p + 1), &bl, sizeof(bl))) {
                    ++g_dockh_scale_patches;
                }
            }
        }
    }
    logf("dockh_scale: patched %llu sites via tramp %#zx (land=%.4f port=%.4f pool=%#x)",
         g_dockh_scale_patches, hs_tramp_va, l_scale, p_scale, g_dockh_scale_pool_off);
}

// HyperOS inlines itemWidth = iconSize + (iconSize * paddingRatio) / 2.0 for every Dock cell
// (16 sites on 308/311, 20 on 8604), all loading the same paddingRatio pool constant (≈0.3517).
// Swap that load for an immediate so the icon-to-icon gap matches iPadOS (~0.28x icon width).
// Must run before install_dockicon_patches(): it rewrites p[-1] (the Dock iconSize load) into
// a `bl`, after which this signature no longer matches.
void install_dockgap_patches(uintptr_t base, uintptr_t min_va, uintptr_t max_va) {
    if ((!g_dockgap_en && !g_pdockgap_en) || min_va >= max_va) return;

    const size_t gap_tramp_va = ((max_va + 15u) & ~size_t(15u)) + 32u;
    const size_t page_end = (max_va + 0xFFFu) & ~size_t(0xFFFu);
    if (gap_tramp_va + 16u > page_end) {
        logf("dockgap: insufficient RX tail slack (%#zx > %#zx)", gap_tramp_va + 16u, page_end);
        return;
    }
    uint8_t tramp[16] = {};
    uint32_t *tw = reinterpret_cast<uint32_t *>(tramp);
    tw[0] = 0x58000050u; // ldr x16, #8
    tw[1] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(tramp + 8) = reinterpret_cast<uint64_t>(hc_dockgap_entry);
    if (!clone_page_write(base + gap_tramp_va, tramp, sizeof(tramp))) {
        logf("dockgap: tramp write failed at %#zx", gap_tramp_va);
        return;
    }

    if (g_resolved.dock_extras_scanned) {
        for (uint8_t i = 0; i < g_resolved.dockgap_count; ++i) {
            const uintptr_t va = g_resolved.dockgap_vas[i];
            if (va < min_va + 12 || va + 20 > max_va) continue;
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[-3] != 0xb846b001u || p[-2] != 0x8b1c8021u || p[-1] != 0xfc417020u ||
                p[2] != 0x1e610802u || p[3] != 0x1e601000u || p[4] != 0x1e601841u) {
                continue;
            }
            const int64_t delta = (static_cast<int64_t>(gap_tramp_va) - static_cast<int64_t>(va + 4)) >> 2;
            if (delta < -(1LL << 25) || delta >= (1LL << 25)) continue;
            const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
            if (p[1] != bl &&
                clone_page_write(reinterpret_cast<uintptr_t>(p + 1), &bl, sizeof(bl))) {
                ++g_dockgap_patches;
            }
        }
    } else {
        // Every site shares one pool entry: pin the first hit's address words so a look-alike
        // sequence loading some other constant is never touched.
        uint32_t pool_w0 = 0;
        uint32_t pool_w1 = 0;
        bool have_pool = false;
        for (uintptr_t va = min_va + 12; va + 20 <= max_va; va += 4) {
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[-3] != 0xb846b001u ||                 // ldur w1, [x0, #0x6b]
                p[-2] != 0x8b1c8021u ||                 // add  x1, x1, x28, lsl #32
                p[-1] != 0xfc417020u ||                 // ldur d0, [x1, #0x17]  (Dock iconSize)
                (p[0] & 0xFFC003FFu) != 0x91400371u ||  // add  x17, x27, #P, lsl #12
                (p[1] & 0xFFC003FFu) != 0xfd400221u ||  // ldr  d1, [x17, #O]  (paddingRatio)
                p[2] != 0x1e610802u ||                  // fmul d2, d0, d1
                p[3] != 0x1e601000u ||                  // fmov d0, #2.0
                p[4] != 0x1e601841u) {                  // fdiv d1, d2, d0
                continue;
            }
            if (!have_pool) {
                pool_w0 = p[0];
                pool_w1 = p[1];
                have_pool = true;
            } else if (p[0] != pool_w0 || p[1] != pool_w1) {
                continue;
            }
            const int64_t delta = (static_cast<int64_t>(gap_tramp_va) - static_cast<int64_t>(va + 4)) >> 2;
            if (delta < -(1LL << 25) || delta >= (1LL << 25)) continue;
            const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
            if (p[1] != bl &&
                clone_page_write(reinterpret_cast<uintptr_t>(p + 1), &bl, sizeof(bl))) {
                ++g_dockgap_patches;
            }
        }
    }
    double ld = 0.60, pd = 0.56;
    memcpy(&ld, &g_dockgap_bits, sizeof(ld));
    memcpy(&pd, &g_pdockgap_bits, sizeof(pd));
    logf("dockgap: patched %llu sites via tramp %#zx (land=%.4f port=%.4f)",
         g_dockgap_patches, gap_tramp_va, ld, pd);
}

void install_dockrecent_patch(uintptr_t base, uintptr_t min_va, uintptr_t max_va) {
    if ((g_dockrecent_val < 0 && g_pdockrecent_val < 0) || min_va >= max_va) return;

    // Locate the unique `mov x5, #3` in Dock_HotSeatsRecentsProvider._fetchAndProcessRecommendItems.
    // Scanning directly works for both static profiles (e.g. 8.01.03.311) and auto-scanned builds.
    uintptr_t target_va = 0;
    if (g_resolved.dock_extras_scanned) {
        if (g_resolved.dock_recent_va >= min_va && g_resolved.dock_recent_va + 12 <= max_va) {
            const uint32_t w = *reinterpret_cast<const uint32_t *>(base + g_resolved.dock_recent_va);
            if (w == 0xaa0503e3u) target_va = g_resolved.dock_recent_va;
        }
        if (!target_va) {
            logf("dockrecent: cached va %#x mismatch, skipping", g_resolved.dock_recent_va);
            return;
        }
    } else {
        int hits = 0;
        for (uintptr_t va = min_va; va + 52u <= max_va; va += 4u) {
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[0] != 0xb84e7001u ||                          // ldur w1, [x0, #0xe7]
                p[1] != 0x8b1c8021u ||                          // add  x1, x1, x28, lsl #32
                p[2] != 0x37200061u ||                          // tbnz w1, #4, .+12
                p[3] != 0xd2800065u ||                          // mov  x5, #3
                p[4] != 0x14000002u ||                          // b    .+8
                (p[5] & 0xFFC003FFu) != 0xf84003a5u ||          // ldur x5, [x29, #imm9]
                (p[6] & 0xFFC003FFu) != 0xf84003a0u ||          // ldur x0, [x29, #imm9]
                (p[7] & 0xFFC003FFu) != 0xf84003a4u ||          // ldur x4, [x29, #imm9]
                p[8] != 0xaa0003e1u ||                          // mov  x1, x0
                p[9] != 0xaa0403e2u ||                          // mov  x2, x4
                p[10] != 0xaa0503e3u ||                         // mov  x3, x5
                (p[11] & 0xFFC003FFu) != 0xf80003a5u ||         // stur x5, [x29, #imm9]
                (p[5] & 0x001FF000u) != (p[11] & 0x001FF000u) || // same stack slot
                (p[12] & 0xFC000000u) != 0x94000000u) {         // bl   <truncate>
                continue;
            }
            target_va = va + 40u; // p[10]: `mov x3, x5` (0xaa0503e3u), convergence of all maxCount paths
            ++hits;
        }
        if (hits != 1) {
            logf("dockrecent: scan hits=%d (expected 1), skipping", hits);
            return;
        }
    }

    // Place 16-byte trampoline in RX tail slack at +48 (after dockicon +0..31 and dockgap +32..47).
    const size_t rec_tramp_va = ((max_va + 15u) & ~size_t(15u)) + 48u;
    const size_t page_end = (max_va + 0xFFFu) & ~size_t(0xFFFu);
    if (rec_tramp_va + 16u > page_end) {
        logf("dockrecent: insufficient RX tail slack (%#zx > %#zx)", rec_tramp_va + 16u, page_end);
        return;
    }
    const int64_t delta =
        (static_cast<int64_t>(rec_tramp_va) - static_cast<int64_t>(target_va)) >> 2;
    if (delta < -(1LL << 25) || delta >= (1LL << 25)) {
        logf("dockrecent: branch out of range (%#zx -> %#zx)", target_va, rec_tramp_va);
        return;
    }

    uint8_t tramp[16] = {};
    uint32_t *tw = reinterpret_cast<uint32_t *>(tramp);
    tw[0] = 0x58000050u; // ldr x16, #8
    tw[1] = 0xD61F0200u; // br x16
    *reinterpret_cast<uint64_t *>(tramp + 8) = reinterpret_cast<uint64_t>(hc_dockrecent_entry);
    if (!clone_page_write(base + rec_tramp_va, tramp, sizeof(tramp))) {
        logf("dockrecent: tramp write failed at %#zx", rec_tramp_va);
        return;
    }

    const uint32_t bl = 0x94000000u | (static_cast<uint32_t>(delta) & 0x03FFFFFFu);
    if (clone_page_write(base + target_va, &bl, sizeof(bl))) {
        ++g_dockrecent_patches;
        logf("dockrecent: patched %#zx via tramp %#zx (land=%d port=%d)",
             target_va, rec_tramp_va, g_dockrecent_val, g_pdockrecent_val);
    } else {
        logf("dockrecent: site write failed at %#zx", target_va);
    }
}

void install_dockallapps_and_swipe_patches(uintptr_t base, uintptr_t min_va, uintptr_t max_va) {
    if ((!g_dockallapps_en && !g_nodrawerswipe_en && !g_norelay_en) || min_va + 0x1000u >= max_va) return;

    uintptr_t cit_beq_va = 0;
    uint32_t lsm_off = 0, norm_off = 0, aa_off = 0;
    int cit_hits = 0;

    uintptr_t aa_factory_va = 0;
    uintptr_t home_factory_va = 0;
    uintptr_t home_call_va = 0;
    uintptr_t rg_tbnz_va = 0;
    uintptr_t asm_tbnz_va = 0;
    uintptr_t goto_state_va = 0;
    uintptr_t tap_skip_va = 0;
    uintptr_t tap_isreg_call_va = 0;
    bool all_ok = false;

    if (g_resolved.dock_extras_scanned) {
        if (g_resolved.cit_beq_va && g_resolved.static_lsm_off &&
            g_resolved.static_state_normal_off && g_resolved.static_state_allapps_off) {
            cit_beq_va = g_resolved.cit_beq_va;
            lsm_off = g_resolved.static_lsm_off;
            norm_off = g_resolved.static_state_normal_off;
            aa_off = g_resolved.static_state_allapps_off;
            cit_hits = 1;
        }
        aa_factory_va = g_resolved.aa_factory_va;
        home_factory_va = g_resolved.home_factory_va;
        home_call_va = g_resolved.home_call_va;
        rg_tbnz_va = g_resolved.rg_tbnz_va;
        asm_tbnz_va = g_resolved.asm_tbnz_va;
        goto_state_va = g_resolved.goto_state_va;
        tap_isreg_call_va = g_resolved.tap_isreg_call_va;
        tap_skip_va = g_resolved.tap_skip_va;
        all_ok = (cit_hits == 1 && aa_factory_va && home_factory_va && home_call_va &&
                  rg_tbnz_va && asm_tbnz_va && goto_state_va && tap_isreg_call_va &&
                  tap_skip_va && g_static_state_mgr_off);
    } else {
        auto find_pro = [&](uintptr_t va) -> uintptr_t {
            if (va < min_va) return 0;
            const uintptr_t stop = (va > min_va + 600u * 4u) ? (va - 600u * 4u) : min_va;
            for (uintptr_t pva = va;; pva -= 4u) {
                if (*reinterpret_cast<const uint32_t *>(base + pva) == kDartPrologueWord) return pva;
                if (pva <= stop || pva < min_va + 4u) break;
            }
            return 0;
        };

        auto find_bl_unique = [&](uintptr_t target_va) -> uintptr_t {
            if (!target_va) return 0;
            uintptr_t hit = 0;
            int cnt = 0;
            for (uintptr_t va = min_va; va + 4u <= max_va; va += 4u) {
                const uint32_t w = *reinterpret_cast<const uint32_t *>(base + va);
                if ((w & 0xFC000000u) != 0x94000000u) continue;
                const int64_t rel = static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4;
                if (static_cast<int64_t>(va) + rel == static_cast<int64_t>(target_va)) {
                    hit = va;
                    ++cnt;
                }
            }
            return cnt == 1 ? hit : 0;
        };

        // 1. Scan AllAppsSwipeController.canInterceptTouch for normal/allApps state check.
        for (uintptr_t va = min_va + 48u; va + 192u <= max_va; va += 4u) {
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[0] != 0xb8457001u || p[1] != 0x8b1c8021u) continue;
            if (p[3] != 0xf9403f40u || (p[4] & 0xFFC003FFu) != 0xf9400000u ||
                p[13] != 0x6b01001fu || (p[14] & 0xFF00001Fu) != 0x54000000u ||
                p[16] != 0xb8457001u || p[17] != 0x8b1c8021u ||
                p[19] != 0xf9403f40u || (p[20] & 0xFFC003FFu) != 0xf9400000u ||
                p[29] != 0x6b01001fu || (p[30] & 0xFF00001Fu) != 0x54000000u) {
                continue;
            }
            uint32_t cur_lsm = 0;
            for (int back = 2; back <= 11; ++back) {
                if (p[-back] == 0xf9403f40u && (p[-back + 1] & 0xFFC003FFu) == 0xf9400000u) {
                    cur_lsm = ((p[-back + 1] >> 10) & 0xFFFu) * 8u;
                    break;
                }
            }
            if (!cur_lsm) continue;
            lsm_off = cur_lsm;
            norm_off = ((p[4] >> 10) & 0xFFFu) * 8u;
            aa_off = ((p[20] >> 10) & 0xFFFu) * 8u;
            cit_beq_va = va + 14u * 4u;
            ++cit_hits;
        }

        if ((g_dockallapps_en || g_norelay_en) && cit_hits == 1) {
            int aa_hits = 0, hm_hits = 0, gts_hits = 0, tap_hits = 0;
            for (uintptr_t va = min_va; va + 128u <= max_va; va += 4u) {
                const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
                if (p[0] == 0xd289c4c0u) {
                    for (int k = 1; k < 32; ++k) {
                        if (p[k] == 0xd280fb02u) { aa_factory_va = find_pro(va); ++aa_hits; break; }
                    }
                } else if (p[0] == 0xd289c540u && va + 160u <= max_va) {
                    for (int k = 1; k < 40; ++k) {
                        if (p[k] == 0xd280fb80u) { home_factory_va = find_pro(va); ++hm_hits; break; }
                    }
                } else if (va + 192u <= max_va &&
                           p[0] == 0xa9bf79fdu && p[1] == 0xaa0f03fdu &&
                           p[3] == 0xf81f83a1u && p[4] == 0xf81f03a2u && p[5] == 0xf81e83a3u &&
                           p[6] == 0xd2800021u && (p[7] & 0xFC000000u) == 0x94000000u &&
                           p[8] == 0xaa0003e1u && p[9] == 0xf85f03a0u && p[11] == 0xb800f020u) {
                    for (int k = 12; k < 48; ++k) {
                        if (p[k] == 0xb8457022u) { goto_state_va = va; ++gts_hits; break; }
                    }
                } else if (va + 240u <= max_va &&
                           (p[0] & 0xFFC003FFu) == 0x91400370u &&
                           (p[1] & 0xFFC003FFu) == 0xf9400210u &&
                           p[2] == 0xf90001f0u && p[3] == 0xf9402b64u &&
                           (p[4] & 0xFC000000u) == 0x94000000u &&
                           p[5] == 0x372002c0u &&
                           p[29] == 0xaa1603e2u && p[32] == 0xaa0003e2u && p[33] == 0xf9403b64u) {
                    tap_isreg_call_va = va + 4u * 4u;
                    tap_skip_va = va + 27u * 4u;
                    ++tap_hits;
                }
            }

            home_call_va = (hm_hits == 1) ? find_bl_unique(home_factory_va) : 0;
            const uintptr_t rg_fn_va = find_pro(home_call_va);
            int rg_tbnz_hits = 0;
            if (rg_fn_va && home_call_va > rg_fn_va) {
                for (uintptr_t va = rg_fn_va; va < home_call_va; va += 4u) {
                    if ((*reinterpret_cast<const uint32_t *>(base + va) & 0xFFF8001Fu) == 0x37200000u) {
                        rg_tbnz_va = va;
                        ++rg_tbnz_hits;
                    }
                }
            }
            const uintptr_t rg_call_va = find_bl_unique(rg_fn_va);
            asm_tbnz_va = (rg_call_va > min_va + 20u) ? (rg_call_va - 20u) : 0;
            const bool asm_tbnz_ok =
                asm_tbnz_va &&
                ((*reinterpret_cast<const uint32_t *>(base + asm_tbnz_va) & 0xFFF8001Fu) == 0x37200000u);

            all_ok = (aa_hits == 1 && aa_factory_va && hm_hits == 1 && home_factory_va &&
                      home_call_va && rg_fn_va && rg_tbnz_hits == 1 && asm_tbnz_ok &&
                      gts_hits == 1 && tap_hits == 1 && g_static_state_mgr_off);
            if (!all_ok) {
                logf("dockallapps: scan incomplete aa=%d(%#zx) hm=%d(%#zx) call=%#zx rg=%#zx tbnz=%d "
                     "asm=%d gts=%d(%#zx) tap=%d(%#zx) sm=%#x",
                     aa_hits, aa_factory_va, hm_hits, home_factory_va, home_call_va, rg_fn_va,
                     rg_tbnz_hits, asm_tbnz_ok ? 1 : 0, gts_hits, goto_state_va, tap_hits, tap_skip_va,
                     g_static_state_mgr_off);
            }
        }
    }

    if (cit_hits == 1) {
        g_static_lsm_off = lsm_off;
        g_static_state_normal_off = norm_off;
        g_static_state_allapps_off = aa_off;
        if (g_nodrawerswipe_en) {
            if (clone_page_write(base + cit_beq_va, &kNop, sizeof(kNop))) {
                ++g_nodrawerswipe_patches;
                logf("nodrawerswipe: patched %#zx (lsm=%#x norm=%#x allapps=%#x)",
                     cit_beq_va, lsm_off, norm_off, aa_off);
            }
        }
    } else {
        logf("nodrawerswipe: canInterceptTouch scan hits=%d, skipping", cit_hits);
    }

    if (g_norelay_en && asm_tbnz_va > min_va + 0x400u) {
        uintptr_t relay_bne_va = 0;
        int relay_hits = 0;
        const uintptr_t lo = asm_tbnz_va - 0x400u;
        for (uintptr_t va = lo; va + 32u <= asm_tbnz_va; va += 4u) {
            const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
            if (p[0] == 0xf85f83a0u &&                 // ldur x0, [x29, #-0x8]
                p[1] == 0xb843b001u &&                 // ldur w1, [x0, #0x3b]
                p[2] == 0x8b1c8021u &&                 // add  x1, x1, x28, lsl #32
                p[3] == 0x6b16003fu &&                 // cmp  w1, w22
                p[4] == 0x54000061u &&                 // b.ne +12 (skip null fallback)
                p[5] == 0xaa1603e0u &&                 // mov  x0, x22 (null)
                (p[6] & 0xFC000000u) == 0x14000000u && // b <skip_relay>
                (p[7] & 0xFC000000u) == 0x94000000u) { // bl <getRelayItems>
                relay_bne_va = va + 4u * 4u;
                ++relay_hits;
            }
        }
        if (relay_hits == 1) {
            if (clone_page_write(base + relay_bne_va, &kNop, sizeof(kNop))) {
                ++g_norelay_patches;
                logf("norelay: patched %#zx", relay_bne_va);
            }
        } else {
            logf("norelay: scan hits=%d (expected 1), skipping", relay_hits);
        }
    }

    if (!g_dockallapps_en || !all_ok) return;

    const size_t right_tramp_va = ((max_va + 15u) & ~size_t(15u)) + 64u;
    const size_t gate_tramp_va = right_tramp_va + 16u;
    const size_t page_end = (max_va + 0xFFFu) & ~size_t(0xFFFu);
    if (gate_tramp_va + 16u > page_end) {
        logf("dockallapps: insufficient RX tail slack (%#zx > %#zx)", gate_tramp_va + 16u, page_end);
        return;
    }
    const int64_t call_delta =
        (static_cast<int64_t>(right_tramp_va) - static_cast<int64_t>(home_call_va)) >> 2;
    const int64_t gate_delta =
        (static_cast<int64_t>(gate_tramp_va) - static_cast<int64_t>(tap_isreg_call_va)) >> 2;
    const int64_t tbnz_delta =
        (static_cast<int64_t>(home_call_va) - static_cast<int64_t>(rg_tbnz_va)) >> 2;
    if (call_delta < -(1LL << 25) || call_delta >= (1LL << 25) ||
        gate_delta < -(1LL << 25) || gate_delta >= (1LL << 25) ||
        tbnz_delta <= 0 || tbnz_delta >= 0x4000) {
        logf("dockallapps: branch out of range call=%lld gate=%lld tbnz=%lld",
             static_cast<long long>(call_delta), static_cast<long long>(gate_delta),
             static_cast<long long>(tbnz_delta));
        return;
    }

    const uint32_t isreg_w = *reinterpret_cast<const uint32_t *>(base + tap_isreg_call_va);
    const int64_t isreg_rel = static_cast<int64_t>(static_cast<int32_t>(isreg_w << 6) >> 6) * 4;
    g_is_registered_addr =
        static_cast<uintptr_t>(static_cast<int64_t>(base + tap_isreg_call_va) + isreg_rel);

    g_allapps_factory_addr = base + aa_factory_va;
    g_home_factory_addr = base + home_factory_va;
    g_goto_state_addr = base + goto_state_va;

    uint8_t tramp[16] = {};
    uint32_t *tw = reinterpret_cast<uint32_t *>(tramp);
    tw[0] = 0x58000050u;
    tw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(tramp + 8) = reinterpret_cast<uint64_t>(hc_right_icon_entry);

    uint8_t gate_tramp[16] = {};
    uint32_t *gw = reinterpret_cast<uint32_t *>(gate_tramp);
    gw[0] = 0x58000050u;
    gw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(gate_tramp + 8) = reinterpret_cast<uint64_t>(hc_allapps_gate_entry);

    uint8_t tap_patch[16] = {};
    uint32_t *tp = reinterpret_cast<uint32_t *>(tap_patch);
    tp[0] = 0x58000050u;
    tp[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(tap_patch + 8) = reinterpret_cast<uint64_t>(hc_allapps_tap_entry);

    const uint32_t bl_tramp = 0x94000000u | (static_cast<uint32_t>(call_delta) & 0x03FFFFFFu);
    const uint32_t bl_gate = 0x94000000u | (static_cast<uint32_t>(gate_delta) & 0x03FFFFFFu);
    const uint32_t tbnz_word = 0x37200000u | (static_cast<uint32_t>(tbnz_delta) << 5);

    if (clone_page_write(base + right_tramp_va, tramp, sizeof(tramp)) &&
        clone_page_write(base + gate_tramp_va, gate_tramp, sizeof(gate_tramp)) &&
        clone_page_write(base + home_call_va, &bl_tramp, sizeof(bl_tramp)) &&
        clone_page_write(base + tap_isreg_call_va, &bl_gate, sizeof(bl_gate)) &&
        clone_page_write(base + rg_tbnz_va, &tbnz_word, sizeof(tbnz_word)) &&
        clone_page_write(base + asm_tbnz_va, &kNop, sizeof(kNop)) &&
        clone_page_write(base + tap_skip_va, tap_patch, sizeof(tap_patch))) {
        g_dockallapps_patches = 5;
        logf("dockallapps: patched asm=%#zx rg=%#zx call=%#zx gate=%#zx tap=%#zx goto=%#zx tramp=%#zx",
             asm_tbnz_va, rg_tbnz_va, home_call_va, tap_isreg_call_va, tap_skip_va, goto_state_va,
             right_tramp_va);
    } else {
        logf("dockallapps: write failed");
    }
}

void install_pdock_splices(uintptr_t base) {
    if (g_p_dockh_splice_en || g_l_dockh_splice_en) {
        install_one_pdock_pool(base, g_resolved.dock_iconh_va, kDockIconHWords[2],
                               kDockIconHWords[3], reinterpret_cast<void *>(hc_p_dockh_entry),
                               &g_p_dockh_resume, &g_p_dockh_pool_off, "pdock_iconh");
    }
    if (g_p_dock_hmargin_en || g_p_dock_minh_en || g_l_dockh_splice_en) {
        install_one_pdock_pool(base, g_resolved.calc_hmargin_va, kCalcHMarginWords[2],
                               kCalcHMarginWords[3],
                               reinterpret_cast<void *>(hc_calc_hmargin_entry),
                               &g_calc_hmargin_resume, &g_calc_hmargin_pool_off, "pdock_hmargin");
        install_one_pdock(base, g_resolved.calc_minh_va, kCalcMinHWords,
                          reinterpret_cast<void *>(hc_calc_minh_entry), &g_calc_minh_resume,
                          "pdock_minh");
    }
}

void install_hidearrow_patch(uintptr_t base) {
    if (!g_resolved.hidearrow_va) return;
    uint32_t *p = reinterpret_cast<uint32_t *>(base + g_resolved.hidearrow_va);
    if (*p != 0xd2800040u && *p != 0xd2800000u) {
        logf("hidearrow: unexpected %#x at %p", *p, p);
        return;
    }
    const uint32_t want = g_hidearrow_en ? 0xd2800000u : 0xd2800040u;
    if (*p == want) return;
    if (clone_page_write(reinterpret_cast<uintptr_t>(p), &want, sizeof(want))) {
        ++g_hidearrow_patches;
        logf("hidearrow: patched %#x -> %#x", g_resolved.hidearrow_va, want);
    }
}

struct DynsymLookupCtx {
    const char *lib_substr;
    bool (*match)(const char *);
    void *result;
};

int dynsym_phdr_cb(struct dl_phdr_info *info, size_t, void *data) {
    auto *ctx = static_cast<DynsymLookupCtx *>(data);
    if (!info || !info->dlpi_name || !strstr(info->dlpi_name, ctx->lib_substr)) {
        return 0;
    }
    const ElfW(Dyn) *dyn = nullptr;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfW(Dyn) *>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 1;

    const uintptr_t base = info->dlpi_addr;
    const ElfW(Sym) *symtab = nullptr;
    const char *strtab = nullptr;
    size_t strsz = 0;
    const uint32_t *hash = nullptr;
    const uint32_t *gnu_hash = nullptr;

    auto norm_ptr = [base](ElfW(Addr) val) -> uintptr_t {
        return (val < base) ? (base + val) : val;
    };

    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB:
                symtab = reinterpret_cast<const ElfW(Sym) *>(norm_ptr(d->d_un.d_ptr));
                break;
            case DT_STRTAB:
                strtab = reinterpret_cast<const char *>(norm_ptr(d->d_un.d_ptr));
                break;
            case DT_STRSZ:
                strsz = d->d_un.d_val;
                break;
            case DT_HASH:
                hash = reinterpret_cast<const uint32_t *>(norm_ptr(d->d_un.d_ptr));
                break;
            case DT_GNU_HASH:
                gnu_hash = reinterpret_cast<const uint32_t *>(norm_ptr(d->d_un.d_ptr));
                break;
            default:
                break;
        }
    }
    if (!symtab || !strtab || !strsz) return 1;

    size_t nsyms = 0;
    if (hash) {
        nsyms = hash[1];
    } else if (gnu_hash) {
        const uint32_t nbuckets = gnu_hash[0];
        const uint32_t symoffset = gnu_hash[1];
        const uint32_t bloom_size = gnu_hash[2];
        const uint64_t *bloom = reinterpret_cast<const uint64_t *>(gnu_hash + 4);
        const uint32_t *buckets = reinterpret_cast<const uint32_t *>(bloom + bloom_size);
        const uint32_t *chains = buckets + nbuckets;
        uint32_t max_sym = 0;
        for (uint32_t i = 0; i < nbuckets; ++i) {
            if (buckets[i] > max_sym) max_sym = buckets[i];
        }
        if (max_sym >= symoffset) {
            uint32_t idx = max_sym;
            while ((chains[idx - symoffset] & 1u) == 0) ++idx;
            nsyms = idx + 1;
        }
    }
    if (!nsyms) return 1;

    for (size_t i = 1; i < nsyms; ++i) {
        const ElfW(Sym) &sym = symtab[i];
        if (sym.st_shndx == SHN_UNDEF || sym.st_value == 0 || sym.st_name >= strsz) continue;
        const char *name = strtab + sym.st_name;
        if (ctx->match(name)) {
            ctx->result = reinterpret_cast<void *>(base + sym.st_value);
            return 1;
        }
    }
    return 1;
}

void *find_loaded_dynsym(const char *lib_substr, bool (*match)(const char *)) {
    DynsymLookupCtx ctx{lib_substr, match, nullptr};
    dl_iterate_phdr(dynsym_phdr_cb, &ctx);
    return ctx.result;
}

struct HyosOptStr {
    uint8_t is_none;
    uint8_t pad[7];
    const char *ptr;
    size_t len;
};
static_assert(sizeof(HyosOptStr) == 24, "HyosOptStr ABI size mismatch");

using PfnLpGetType = int32_t (*)(const void *lp);
using PfnLpAddExtraFlags = void (*)(void *lp, uint32_t flags);
using PfnLpGetTitle = HyosOptStr (*)(const void *lp);
using PfnLpWriteToParcel = uint64_t (*)(void *lp, void *parcel);

PfnLpGetType g_fn_lp_get_type = nullptr;
PfnLpAddExtraFlags g_fn_lp_add_extra_flags = nullptr;
PfnLpGetTitle g_fn_lp_get_title = nullptr;
PfnLpWriteToParcel g_orig_lp_write_to_parcel = nullptr;
unsigned long long g_hidegesture_title_logs = 0;

uint64_t hooked_lp_write_to_parcel(void *lp, void *parcel) {
    __atomic_fetch_add(&g_hidegesture_hits, 1, __ATOMIC_RELAXED);
    if (g_hidegesture_en && lp && g_fn_lp_get_type && g_fn_lp_add_extra_flags) {
        if (g_fn_lp_get_type(lp) == 1) {
            bool is_launcher = true;
            if (g_fn_lp_get_title) {
                const HyosOptStr title = g_fn_lp_get_title(lp);
                if (__atomic_load_n(&g_hidegesture_title_logs, __ATOMIC_RELAXED) < 8) {
                    const unsigned long long seq =
                        __atomic_fetch_add(&g_hidegesture_title_logs, 1, __ATOMIC_RELAXED);
                    if (seq < 8) {
                        const int plen = (title.is_none == 0 && title.ptr && title.len < 256)
                                             ? static_cast<int>(title.len)
                                             : 0;
                        logf("hidegesture: type=1 is_none=%u title=%.*s",
                             static_cast<unsigned>(title.is_none), plen,
                             plen > 0 ? title.ptr : "");
                    }
                }
                is_launcher = (title.is_none == 0 && title.ptr != nullptr &&
                               title.len > 0 && title.len < 256 &&
                               memmem(title.ptr, title.len, "Launcher", 8) != nullptr);
            }
            if (is_launcher) {
                g_fn_lp_add_extra_flags(lp, 0x2000u); // EXTRA_FLAG_HIDE_NAV_BAR_VISUAL
                __atomic_fetch_add(&g_hidegesture_applied, 1, __ATOMIC_RELAXED);
            }
        }
    }
    return g_orig_lp_write_to_parcel(lp, parcel);
}

bool match_lp_write_to_parcel(const char *name) {
    return strstr(name, "13WindowManager12LayoutParams") != nullptr &&
           strstr(name, "10Parcelable15write_to_parcel") != nullptr;
}

void install_hidegesture_hook() {
    if (g_hidegesture_installed) return;
    char hg[PROP_VALUE_MAX] = {};
    g_hidegesture_en = 1;
    if (__system_property_get("debug.kpad.hidegesture", hg) > 0 && hg[0] == '0') {
        g_hidegesture_en = 0;
        g_hidegesture_installed = true;
        logf("hidegesture: disabled by prop");
        return;
    }

    auto resolve_ui_sym = [](const char *sym_name, bool (*exact)(const char *)) -> void * {
        void *p = dlsym(RTLD_DEFAULT, sym_name);
        if (p) return p;
        return find_loaded_dynsym("libhyper_os_ui_public.so", exact);
    };

    g_fn_lp_get_type = reinterpret_cast<PfnLpGetType>(resolve_ui_sym(
        "LayoutParams_get_type",
        [](const char *n) { return strcmp(n, "LayoutParams_get_type") == 0; }));
    g_fn_lp_add_extra_flags = reinterpret_cast<PfnLpAddExtraFlags>(resolve_ui_sym(
        "LayoutParams_add_extra_flags",
        [](const char *n) { return strcmp(n, "LayoutParams_add_extra_flags") == 0; }));
    g_fn_lp_get_title = reinterpret_cast<PfnLpGetTitle>(resolve_ui_sym(
        "LayoutParams_get_title",
        [](const char *n) { return strcmp(n, "LayoutParams_get_title") == 0; }));

    void *target = find_loaded_dynsym("libhyper_os_aidl.dylib.so", match_lp_write_to_parcel);
    if (!target || !g_fn_lp_get_type || !g_fn_lp_add_extra_flags) {
        logf("hidegesture: resolve failed target=%p get_type=%p add_flags=%p get_title=%p",
             target, reinterpret_cast<void *>(g_fn_lp_get_type),
             reinterpret_cast<void *>(g_fn_lp_add_extra_flags),
             reinterpret_cast<void *>(g_fn_lp_get_title));
        return;
    }
    if (!ensure_dart_island()) return;

    void *orig = nullptr;
    if (dart_clone_hook(target, reinterpret_cast<void *>(hooked_lp_write_to_parcel),
                        &orig, "LayoutParams.write_to_parcel")) {
        g_orig_lp_write_to_parcel = reinterpret_cast<PfnLpWriteToParcel>(orig);
        g_hidegesture_installed = true;
        logf("hidegesture: hook installed target=%p island=%p", target, orig);
    }
}

void install_dockradius_patch(uintptr_t base) {
    if (!g_dockradius_en || !g_resolved.dock_radius_va) return;
    static const struct {
        double dp;
        uint32_t word;
    } kOpt[] = {
        {4.0, 0x1e621001u},  {5.0, 0x1e629001u},  {6.0, 0x1e631001u},  {7.0, 0x1e639001u},
        {8.0, 0x1e641001u},  {9.0, 0x1e645001u},  {10.0, 0x1e649001u}, {11.0, 0x1e64d001u},
        {12.0, 0x1e651001u}, {13.0, 0x1e655001u}, {14.0, 0x1e659001u}, {15.0, 0x1e65d001u},
        {16.0, 0x1e661001u}, {18.0, 0x1e665001u}, {20.0, 0x1e669001u}, {22.0, 0x1e66d001u},
        {24.0, 0x1e671001u}, {26.0, 0x1e675001u}, {28.0, 0x1e679001u}, {30.0, 0x1e67d001u},
    };
    double want = 12.0;
    memcpy(&want, &g_dockradius_bits, sizeof(want));
    uint32_t chosen = kOpt[0].word;
    double best = 1e9;
    for (const auto &o : kOpt) {
        double d = o.dp > want ? o.dp - want : want - o.dp;
        if (d < best) {
            best = d;
            chosen = o.word;
        }
    }
    uint32_t *p = reinterpret_cast<uint32_t *>(base + g_resolved.dock_radius_va);
    if ((*p & 0xFFE01FFFu) != 0x1e601001u) {
        logf("dockradius: unexpected %#x at %p", *p, p);
        return;
    }
    if (*p != chosen) {
        if (clone_page_write(reinterpret_cast<uintptr_t>(p), &chosen, sizeof(chosen))) {
            ++g_dockradius_patches;
            logf("dockradius: patched %#x", chosen);
        }
    }
    uint32_t *pe = reinterpret_cast<uint32_t *>(base + g_resolved.dock_radius_va + 0x20u);
    if (*pe == 0x1e601866u || *pe == 0x1e604066u) {
        const uint32_t want_e = g_dockedge_en ? 0x1e604066u : 0x1e601866u;
        if (*pe != want_e &&
            clone_page_write(reinterpret_cast<uintptr_t>(pe), &want_e, sizeof(want_e))) {
            logf("dockedge: patched %#x -> %#x", g_resolved.dock_radius_va + 0x20u, want_e);
        }
    }
}

void install_dotsize_patch(uintptr_t base) {
    if (!g_dotsize_en || !g_resolved.dot_size_va[0] || !g_resolved.dot_size_va[1]) return;
    static const struct {
        double dp;
        uint32_t word_d0;
    } kOpt[] = {
        {4.0, 0x1e621000u},  {4.5, 0x1e625000u},  {5.0, 0x1e629000u},
        {5.5, 0x1e62d000u},  {6.0, 0x1e631000u},  {6.5, 0x1e635000u},
        {7.0, 0x1e639000u},  {7.5, 0x1e63d000u},  {8.0, 0x1e641000u},
        {9.0, 0x1e645000u},  {10.0, 0x1e649000u}, {11.0, 0x1e64d000u},
        {12.0, 0x1e651000u}, {13.0, 0x1e655000u}, {14.0, 0x1e659000u},
        {15.0, 0x1e65d000u}, {16.0, 0x1e661000u}, {18.0, 0x1e665000u},
        {20.0, 0x1e669000u},
    };
    double want = 14.0;
    memcpy(&want, &g_dotsize_bits, sizeof(want));
    uint32_t chosen0 = kOpt[0].word_d0;
    double best = 1e9;
    for (const auto &o : kOpt) {
        double d = o.dp > want ? o.dp - want : want - o.dp;
        if (d < best) {
            best = d;
            chosen0 = o.word_d0;
        }
    }
    const uint32_t chosen1 = chosen0 | 1u;
    for (int i = 0; i < 2; ++i) {
        uint32_t *p0 = reinterpret_cast<uint32_t *>(base + g_resolved.dot_size_va[i] + 12);
        uint32_t *p1 = reinterpret_cast<uint32_t *>(base + g_resolved.dot_size_va[i] + 20);
        const bool ok0 = (*p0 == 0xfc407000u) || ((*p0 & 0xFFE01FFFu) == 0x1e601000u);
        const bool ok1 = (*p1 == 0xfc40f001u) || ((*p1 & 0xFFE01FFFu) == 0x1e601001u);
        if (!ok0 || !ok1) {
            logf("dotsize[%d]: unexpected %#x/%#x", i, *p0, *p1);
            continue;
        }
        if (*p0 != chosen0 &&
            clone_page_write(reinterpret_cast<uintptr_t>(p0), &chosen0, sizeof(chosen0))) {
            ++g_dotsize_patches;
        }
        if (*p1 != chosen1 &&
            clone_page_write(reinterpret_cast<uintptr_t>(p1), &chosen1, sizeof(chosen1))) {
            ++g_dotsize_patches;
        }
    }
}

void install_screen_mb_splice(uintptr_t base) {
    if ((!g_dock_bottom_en && !g_p_dock_bottom_en) || !g_resolved.screen_mb_va) return;
    const uint32_t va = g_resolved.screen_mb_va + 0x28u;
    if (va + 16 > g_max_exec_va) return;
    uint32_t *site = reinterpret_cast<uint32_t *>(base + va);
    if (site[0] == 0x58000050u && site[1] == 0xD61F0200u) return;
    if (site[0] != 0xf9403f40u || site[2] != 0x6b16001fu) {
        logf("screen_mb: unexpected %#x/%#x at %p", site[0], site[2], site);
        return;
    }
    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(hc_screen_mb_entry);
    if (clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        logf("screen_mb: splice installed site=%p", site);
    }
}

void install_indspace_patch(uintptr_t base) {
    if (!g_indspace_en || !g_resolved.indspace_va) return;
    static const struct {
        double dp;
        uint32_t word;
    } kOpt[] = {
        {2.0, 0x1e601000u}, {3.0, 0x1e611000u}, {4.0, 0x1e621000u}, {5.0, 0x1e629000u},
        {6.0, 0x1e631000u}, {8.0, 0x1e641000u}, {10.0, 0x1e649000u},
        {12.0, 0x1e651000u}, {14.0, 0x1e659000u}, {16.0, 0x1e661000u},
        {18.0, 0x1e665000u}, {20.0, 0x1e669000u},
    };
    double want = 0;
    memcpy(&want, &g_indspace_bits, sizeof(want));
    uint32_t chosen = kOpt[0].word;
    double best = 1e9;
    for (const auto &o : kOpt) {
        double d = o.dp > want ? o.dp - want : want - o.dp;
        if (d < best) {
            best = d;
            chosen = o.word;
        }
    }
    uint32_t *p = reinterpret_cast<uint32_t *>(base + g_resolved.indspace_va);
    if (*p == chosen) return;
    if (*p != 0xfc47f000u) {
        logf("indspace: unexpected %#x at %p", *p, p);
        return;
    }
    if (clone_page_write(reinterpret_cast<uintptr_t>(p), &chosen, sizeof(chosen))) {
        ++g_indspace_patches;
        logf("indspace: patched %#x", chosen);
    }
}

double read_prop_double(const char *name, double def_val) {
    char v[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, v) > 0) {
        char *end = nullptr;
        double d = strtod(v, &end);
        if (end != v) return d;
    }
    return def_val;
}

void init_config_from_props() {
    char cl[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.crashlog", cl) > 0 && cl[0] == '1') {
        g_crashlog_en = 1;
    }

    char off[PROP_VALUE_MAX] = {};
    const bool padgrid_off =
        __system_property_get("debug.kpad.padgrid", off) > 0 && off[0] == '0';

    if (padgrid_off) {
        g_cfg_en = 0;
        logf("dart cfg disabled by debug.kpad.padgrid=0");
    } else {
        double cw = read_prop_double("debug.kpad.cellw", 127.0);
        if (cw <= 0) cw = 127.0;
        memcpy(&g_cfg_bits, &cw, sizeof(cw));
        g_cfg_en = 1;

        double pd = read_prop_double("debug.kpad.cellpad", 143.27);
        if (pd <= 0) pd = 143.27;
        memcpy(&g_cfg_pad_bits, &pd, sizeof(pd));
        g_cfg_pad_en = 1;
        logf("dart cfg cellw=%.2f cellpad=%.2f dp", cw, pd);
    }

    double shift_dp = read_prop_double("debug.kpad.cellshift", 17.0);
    if (shift_dp > -100.0 && shift_dp < 100.0 && shift_dp != 0.0) {
        memcpy(&g_toppad_bits, &shift_dp, sizeof(shift_dp));
        g_toppad_en = 1;
        logf("toppad: %.2f dp", shift_dp);
    }

    char rows_s[PROP_VALUE_MAX] = {};
    long rows_val = 4;
    if (__system_property_get("debug.kpad.rows", rows_s) > 0) {
        long parsed = strtol(rows_s, nullptr, 10);
        if (parsed > 0 && parsed <= 13) rows_val = parsed;
    }
    g_rows_val = static_cast<uint64_t>(rows_val);
    g_rows_en = 1;

    char pcols_s[PROP_VALUE_MAX] = {};
    long pcols_val = padgrid_off ? 4 : 5;
    if (!padgrid_off && __system_property_get("debug.kpad.pcols", pcols_s) > 0) {
        long parsed = strtol(pcols_s, nullptr, 10);
        if (parsed == 4 || parsed == 5) pcols_val = parsed;
    }
    g_p_cols_val = static_cast<uint64_t>(pcols_val);

    g_orient_noreflow_en = (g_rows_val >= 5 || g_p_cols_val >= 5) ? 1 : 0;
    char rrf[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.rotreflow", rrf) > 0) {
        if (rrf[0] == '1') g_orient_noreflow_en = 0;
        else if (rrf[0] == '0') g_orient_noreflow_en = 1;
    }

    double ch = read_prop_double("debug.kpad.cellh", 90.0);
    if (ch <= 0) ch = 90.0;
    memcpy(&g_cellh_bits, &ch, sizeof(ch));
    g_cellh_en = 1;
    logf("dart grid rows=%ld cellh=%.2f dp orient_noreflow=%d", rows_val, ch, g_orient_noreflow_en);

    double isz = read_prop_double("debug.kpad.iconsize", 60.0);
    if (isz < 0) {
        g_icon_en = 0;
    } else {
        if (isz == 0) isz = 60.0;
        memcpy(&g_icon_bits, &isz, sizeof(isz));
        g_icon_en = 1;
    }

    double itp = read_prop_double("debug.kpad.icontop", 0.0);
    if (itp < 0) {
        g_icontop_en = 0;
    } else if (g_cellh_en && g_icon_en) {
        if (itp == 0.0) itp = (ch - isz) * 0.5;
        if (itp > 0.0) {
            memcpy(&g_icontop_bits, &itp, sizeof(itp));
            g_icontop_en = 1;
        }
    }

    double di = read_prop_double("debug.kpad.dockicon", 60.5);
    if (di < 0) {
        g_dockicon_en = 0;
    } else {
        if (di == 0) di = 60.5;
        memcpy(&g_dockicon_bits, &di, sizeof(di));
        g_dockicon_en = 1;
    }
    double dh = (g_dockicon_en ? di : isz) * 1.35;
    double ldhv = read_prop_double("debug.kpad.dockh", 95.5);
    if (ldhv >= 0) {
        if (ldhv == 0) ldhv = dh;
        dh = ldhv;
        memcpy(&g_l_dockh_bits, &dh, sizeof(dh));
        g_l_dockh_splice_en = 1;
    }
    if (g_dockicon_en || g_icon_en || g_l_dockh_splice_en) {
        memcpy(&g_dockh_bits, &dh, sizeof(dh));
        g_dockh_en = 1;
    }
    double lindh = read_prop_double("debug.kpad.lindh", 47.5);
    if (lindh > 0) {
        memcpy(&g_l_indh_bits, &lindh, sizeof(lindh));
        g_l_indh_en = 1;
    }
    double db = read_prop_double("debug.kpad.dockbottom", 6.5);
    if (db >= 0) {
        memcpy(&g_dock_bottom_bits, &db, sizeof(db));
        g_dock_bottom_en = 1;
    } else {
        double stock_db = 16.0;
        memcpy(&g_dock_bottom_bits, &stock_db, sizeof(stock_db));
    }
    double pdb = read_prop_double("debug.kpad.pdockbottom", 4.5);
    if (pdb >= 0) {
        memcpy(&g_p_dock_bottom_bits, &pdb, sizeof(pdb));
        g_p_dock_bottom_en = 1;
    } else {
        double stock_pdb = 16.0;
        memcpy(&g_p_dock_bottom_bits, &stock_pdb, sizeof(stock_pdb));
    }
    logf("dart icon=%.2f icontop=%.2f dockicon=%.2f(h=%.2f) lindh=%.2f dockbot=%.2f/%.2f dp",
         isz, itp, di, dh, lindh, db, pdb);

    // Home app icons are sized by the ShortcutConfigManager.initConfig snapshot,
    // so the icon size is spliced there too (the icon decoder follows the live
    // IconConfig it updates, while Dock reads are decoupled via _dockGridConfig).
    // debug.kpad.iconsnap=0 leaves the stock size.
    g_snap_en = 1;
    char snp[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.iconsnap", snp) > 0 && snp[0] == '0') {
        g_snap_en = 0;
        logf("snap: icon snapshot splice disabled by debug.kpad.iconsnap=0");
    }
    // snaplive=0 keeps the live IconConfig/GridConfig at the stock value, so the
    // icon decoder stays unchanged; only the snapshot grows.
    char snl[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.snaplive", snl) > 0 && snl[0] == '0') {
        g_snap_live_en = 0;
        logf("snap: live IconConfig left at stock (debug.kpad.snaplive=0)");
    }

    // Portrait geometry: 5x6 (iPad mini pure-icon) by default, or 4x6 via debug.kpad.pcols=4.
    const bool p5 = (g_p_cols_val == 5);
    double pw = read_prop_double("debug.kpad.pcellw", p5 ? 95.5 : 138.0);
    if (pw > 0) {
        memcpy(&g_p_cellw_bits, &pw, sizeof(pw));
        g_p_cellw_en = 1;
    }
    double ph = read_prop_double("debug.kpad.pcellh", p5 ? 126.0 : 134.0);
    if (ph > 0) {
        memcpy(&g_p_cellh_bits, &ph, sizeof(ph));
        g_p_cellh_en = 1;
    }
    double pi = read_prop_double("debug.kpad.piconsize", p5 ? 60.0 : 59.5);
    if (pi > 0) {
        memcpy(&g_p_icon_bits, &pi, sizeof(pi));
        g_p_icon_en = 1;
    }
    double pit = read_prop_double("debug.kpad.picontop", (ph - pi) * 0.5);
    if (pit > 0) {
        memcpy(&g_p_icontop_bits, &pit, sizeof(pit));
        g_p_icontop_en = 1;
    }
    double plp = read_prop_double("debug.kpad.pcellpad", p5 ? 88.92 : 51.67);
    if (plp > 0) {
        memcpy(&g_p_pad_bits, &plp, sizeof(plp));
        g_p_pad_en = 1;
    }
    double ptp = read_prop_double("debug.kpad.ptoppad", p5 ? 86.0 : 60.0);
    if (ptp > 0) {
        memcpy(&g_p_toppad_bits, &ptp, sizeof(ptp));
        g_p_toppad_en = 1;
    }
    double pdi = read_prop_double("debug.kpad.pdockicon", 58.0);
    if (pdi < 0) {
        g_p_dockicon_en = 0;
    } else {
        if (pdi == 0) pdi = 58.0;
        memcpy(&g_p_dockicon_bits, &pdi, sizeof(pdi));
        g_p_dockicon_en = 1;
    }
    double pdh = (g_p_dockicon_en ? pdi : pi) * 1.35;
    double pdhv = read_prop_double("debug.kpad.pdockh", 78.0);
    if (pdhv >= 0) {
        if (pdhv == 0) pdhv = pdh;
        pdh = pdhv;
        g_p_dockh_splice_en = 1;
    }
    if (g_p_dockicon_en || g_p_icon_en) {
        memcpy(&g_p_dockh_bits, &pdh, sizeof(pdh));
        g_p_dockh_en = 1;
    }
    double pindh = read_prop_double("debug.kpad.pindh", 144.0);
    if (pindh > 0) {
        memcpy(&g_p_indh_bits, &pindh, sizeof(pindh));
        g_p_indh_en = 1;
    }
    double phm = read_prop_double("debug.kpad.pdockhmargin", 15.0);
    if (phm >= 0) {
        memcpy(&g_p_dock_hmargin_bits, &phm, sizeof(phm));
        g_p_dock_hmargin_en = 1;
    }
    double pmh = read_prop_double("debug.kpad.pdockminh", p5 ? 72.0 : 58.0);
    if (pmh > 0) {
        memcpy(&g_p_dock_minh_bits, &pmh, sizeof(pmh));
        g_p_dock_minh_en = 1;
    }
    logf("dart portrait extra: pindh=%.2f dockh=%.2f hmargin=%.2f minh=%.2f", pindh, pdh, phm, pmh);
    logf("dart portrait: pcols=%llu cellw=%.2f cellh=%.2f icon=%.2f icontop=%.2f leftpad=%.2f toppad=%.2f pdock=%.2f(h=%.2f)",
         static_cast<unsigned long long>(g_p_cols_val), pw, ph, pi, pit, plp, ptp, pdi, pdh);

    double indv = read_prop_double("debug.kpad.indspace", 2.0);
    if (indv > 0) {
        memcpy(&g_indspace_bits, &indv, sizeof(indv));
        g_indspace_en = 1;
    }

    char ha[PROP_VALUE_MAX] = {};
    g_hidearrow_en = 1;
    if (__system_property_get("debug.kpad.hidearrow", ha) > 0 && ha[0] == '0') {
        g_hidearrow_en = 0;
    }

    // Rendered Dock radius = 18.25 + 1.625 * 12.0 = 37.75 dp (37.9 dp / ~39.6% of 95.5 dp),
    // matching iPadOS 26 concentric squircle Dock; 20.0+ dp saturates to 47.75 dp (50% full semicircle).
    double dr = read_prop_double("debug.kpad.dockradius", 12.0);
    if (dr > 0) {
        memcpy(&g_dockradius_bits, &dr, sizeof(dr));
        g_dockradius_en = 1;
    }

    char de[PROP_VALUE_MAX] = {};
    g_dockedge_en = 0;
    if (__system_property_get("debug.kpad.dockedge", de) > 0 && de[0] == '1') {
        g_dockedge_en = 1;
    }

    double dg = read_prop_double("debug.kpad.dockgap", 0.58);
    if (dg < 0) {
        g_dockgap_en = 0;
    } else {
        if (dg == 0) dg = 0.58;
        memcpy(&g_dockgap_bits, &dg, sizeof(dg));
        g_dockgap_en = 1;
    }
    double pdg = read_prop_double("debug.kpad.pdockgap", 0.48);
    if (pdg < 0) {
        g_pdockgap_en = 0;
    } else {
        if (pdg == 0) pdg = 0.48;
        memcpy(&g_pdockgap_bits, &pdg, sizeof(pdg));
        g_pdockgap_en = 1;
    }
    logf("dockgap cfg: land=%.4f(en=%d) port=%.4f(en=%d)", dg, g_dockgap_en, pdg, g_pdockgap_en);

    g_dockrecent_val = 3;
    char dr_s[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.dockrecent", dr_s) > 0) {
        char *end = nullptr;
        long v = strtol(dr_s, &end, 10);
        if (end != dr_s) {
            if (v < 0) g_dockrecent_val = -1;
            else if (v > 3) g_dockrecent_val = 3;
            else g_dockrecent_val = static_cast<int>(v);
        }
    }
    g_pdockrecent_val = 3;
    char pdr_s[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.pdockrecent", pdr_s) > 0) {
        char *end = nullptr;
        long v = strtol(pdr_s, &end, 10);
        if (end != pdr_s) {
            if (v < 0) g_pdockrecent_val = -1;
            else if (v > 3) g_pdockrecent_val = 3;
            else g_pdockrecent_val = static_cast<int>(v);
        }
    }
    logf("dockrecent cfg: land=%d port=%d", g_dockrecent_val, g_pdockrecent_val);

    g_dockallapps_en = 1;
    char daa[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.dockallapps", daa) > 0 && daa[0] == '0') {
        g_dockallapps_en = 0;
    }
    g_nodrawerswipe_en = 1;
    char nds[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.nodrawerswipe", nds) > 0 && nds[0] == '0') {
        g_nodrawerswipe_en = 0;
    }
    g_norelay_en = 1;
    char nrl[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.norelay", nrl) > 0 && nrl[0] == '0') {
        g_norelay_en = 0;
    }
    logf("dockallapps cfg: en=%d nodrawerswipe=%d norelay=%d", g_dockallapps_en, g_nodrawerswipe_en, g_norelay_en);

    double ds = read_prop_double("debug.kpad.dotsize", 16.0);
    if (ds > 0) {
        memcpy(&g_dotsize_bits, &ds, sizeof(ds));
        g_dotsize_en = 1;
    }

    double lsz = read_prop_double("debug.kpad.labelsize", 10.0);
    if (lsz < 0) {
        g_labelsz_en = 0;
    } else {
        if (lsz == 0) lsz = 10.0;
        if (lsz < 6.0) lsz = 6.0;
        if (lsz > 20.0) lsz = 20.0;
        double scale = lsz / 14.0;
        memcpy(&g_labelsz_scale_bits, &scale, sizeof(scale));
        g_labelsz_en = 1;
    }

    char lwt[PROP_VALUE_MAX] = {};
    g_labelwt_weight = 600;
    if (__system_property_get("debug.kpad.labelwt", lwt) > 0) {
        long req = strtol(lwt, nullptr, 10);
        if (req <= 0) g_labelwt_weight = 0;
        else if (req == 500) g_labelwt_weight = 500;
        else g_labelwt_weight = 600;
    }
    logf("label: size=%.2f weight=%d", lsz, g_labelwt_weight);

    g_split_en = 1;
    char spl[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.splitlayout", spl) > 0 && spl[0] == '0') {
        g_split_en = 0;
        logf("split: splitlayout disabled by debug.kpad.splitlayout=0");
    }
    g_rotswap_en = 1;
    char rsw[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.rotswap", rsw) > 0 && rsw[0] == '0') {
        g_rotswap_en = 0;
        logf("split: synchronous hotswap disabled by debug.kpad.rotswap=0");
    }
    char spr[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.splitreset", spr) > 0 && spr[0] == '1') {
        kpad_split_set_reset(true);
        logf("split: sidecar reset requested by debug.kpad.splitreset=1");
    }
}

bool install_launcher_db_orient_patch() {
    ImageBaseCtx lctx{};
    dl_iterate_phdr(find_libapp_launcher_cb, &lctx);
    if (lctx.count == 0) {
        logf("db_noreflow: libapp_launcher.so not loaded");
        return false;
    }
    uint32_t fn_va = g_resolved.launcher_check_db_orient_va;
    uint32_t call_va = g_resolved.launcher_check_db_orient_call_va;
    if (!fn_va || !call_va) {
        const uintptr_t lbase = lctx.bases[0];
        const size_t min_va = lctx.min_exec_va[0];
        const size_t max_va = lctx.max_exec_va[0];
        if (max_va > min_va + 0x1000 &&
            scan_libapp_launcher_orient(reinterpret_cast<const uint8_t *>(lbase + min_va),
                                        max_va - min_va, static_cast<uint32_t>(min_va),
                                        &fn_va, &call_va)) {
            g_resolved.launcher_check_db_orient_va = fn_va;
            g_resolved.launcher_check_db_orient_call_va = call_va;
            logf("db_noreflow: auto-scanned launcher fn=%#x call=%#x", fn_va, call_va);
        }
    }
    if (!fn_va) return false;
    bool any_ok = false;
    for (int i = 0; i < lctx.count; ++i) {
        const uintptr_t base = lctx.bases[i];
        const size_t max_va = lctx.max_exec_va[i];
        if (max_va < fn_va + 16 || max_va < call_va + 4) continue;
        const uint32_t cw = *reinterpret_cast<const uint32_t *>(base + call_va);
        if ((cw & 0xFC000000u) != 0x94000000u) {
            logf("db_noreflow: callsite mismatch at %#x", call_va);
            continue;
        }
        uint32_t *site = reinterpret_cast<uint32_t *>(base + fn_va);
        if (*site == kRetInsn) {
            any_ok = true;
            continue;
        }
        if (!match_words(site, kLauncherCheckDbOrientWords, 4)) {
            logf("db_noreflow: prologue mismatch at %p", site);
            continue;
        }
        if (clone_page_write(reinterpret_cast<uintptr_t>(site), &kRetInsn, sizeof(kRetInsn))) {
            ++g_db_noreflow_patches;
            any_ok = true;
            logf("db_noreflow: patched libapp_launcher check_db_orient at %p", site);
        } else {
            logf("db_noreflow: write failed at %p", site);
        }
    }
    return any_ok;
}

bool install_orient_reload_splice(uintptr_t base) {
    if (!g_split_en || !g_resolved.check_orient_epilogue_va || !g_resolved.on_mode_change_va) {
        return false;
    }
    uint32_t *site = reinterpret_cast<uint32_t *>(base + g_resolved.check_orient_epilogue_va);
    if (site[0] == 0x58000050u && site[1] == 0xD61F0200u) return true;
    if (!match_words(site, kCheckOrientEpilogueWords, 4)) {
        logf("split: epilogue mismatch at %p", site);
        return false;
    }
    const uint32_t *omc = reinterpret_cast<const uint32_t *>(base + g_resolved.on_mode_change_va);
    if (*omc != kDartPrologueWord) {
        logf("split: onLauncherModeChange prologue mismatch at %p", omc);
        return false;
    }
    g_static_model_mgr_off = g_resolved.static_model_mgr_off;
    g_static_state_mgr_off = g_resolved.static_state_mgr_off;
    g_static_grid_ctrl_off = g_resolved.static_grid_ctrl_off;
    g_static_ws_ctrl_off = g_resolved.static_ws_ctrl_off;
    g_static_model_proc_off = g_resolved.static_model_proc_off;
    g_on_mode_change_addr = base + g_resolved.on_mode_change_va;
    g_check_orient_ret_pc = base + g_resolved.check_orient_epilogue_va;

    if (g_resolved.get_db_orient_key_va && g_resolved.save_db_orient_va) {
        const uint32_t *gk = reinterpret_cast<const uint32_t *>(base + g_resolved.get_db_orient_key_va);
        const uint32_t *sv = reinterpret_cast<const uint32_t *>(base + g_resolved.save_db_orient_va);
        if (*gk == kDartPrologueWord && *sv == kDartPrologueWord) {
            g_get_db_orient_key_addr = base + g_resolved.get_db_orient_key_va;
            g_save_db_orient_addr = base + g_resolved.save_db_orient_va;
        }
    }

    g_hotswap_ready = 0;
    if (g_rotswap_en && g_static_ws_ctrl_off && g_static_model_proc_off &&
        g_resolved.ws_gen_empty_screen_va && g_resolved.ws_add_screen_va &&
        g_resolved.ws_reorder_screens_va && g_resolved.ws_bind_screen_removed_va &&
        g_resolved.rxlist_add_va && g_resolved.rx_refresh_va &&
        g_resolved.cell_update_occupied_va && g_resolved.proc_rebuild_region_va) {
        const struct {
            const char *name;
            uint32_t va;
            uintptr_t *out;
        } kFns[] = {
            {"ws_gen_empty_screen", g_resolved.ws_gen_empty_screen_va, &g_ws_gen_empty_screen_addr},
            {"ws_add_screen", g_resolved.ws_add_screen_va, &g_ws_add_screen_addr},
            {"ws_reorder_screens", g_resolved.ws_reorder_screens_va, &g_ws_reorder_screens_addr},
            {"ws_bind_screen_removed", g_resolved.ws_bind_screen_removed_va,
             &g_ws_bind_screen_removed_addr},
            {"rxlist_add", g_resolved.rxlist_add_va, &g_rxlist_add_addr},
            {"rx_refresh", g_resolved.rx_refresh_va, &g_rx_refresh_addr},
            {"cell_update_occupied", g_resolved.cell_update_occupied_va,
             &g_cell_update_occupied_addr},
            {"proc_rebuild_region", g_resolved.proc_rebuild_region_va, &g_proc_rebuild_region_addr},
        };
        bool all_ok = true;
        for (const auto &f : kFns) {
            const uint32_t *fn = reinterpret_cast<const uint32_t *>(base + f.va);
            if (*fn != kDartPrologueWord) {
                logf("split: hotswap prologue mismatch %s at %#x (%#x)", f.name, f.va, *fn);
                all_ok = false;
                break;
            }
            *f.out = base + f.va;
        }
        if (all_ok) {
            g_hotswap_ready = 1;
            logf("split: hotswap ready (ret_pc=%p)",
                 reinterpret_cast<void *>(g_check_orient_ret_pc));
        }
    }

    uint8_t patch[16] = {};
    uint32_t *pw = reinterpret_cast<uint32_t *>(patch);
    pw[0] = 0x58000050u;
    pw[1] = 0xD61F0200u;
    *reinterpret_cast<uint64_t *>(patch + 8) = reinterpret_cast<uint64_t>(hc_orient_reload_entry);
    if (!clone_page_write(reinterpret_cast<uintptr_t>(site), patch, sizeof(patch))) {
        g_on_mode_change_addr = 0;
        logf("split: write failed at %p", site);
        return false;
    }
    logf("split: orient reload splice installed site=%p target=%p", site,
         reinterpret_cast<void *>(g_on_mode_change_addr));
    return true;
}

struct CensusGuard {
    int *flag;
    explicit CensusGuard(int *p) : flag(p) {
        if (__atomic_test_and_set(flag, __ATOMIC_ACQUIRE)) flag = nullptr;
    }
    ~CensusGuard() {
        if (flag) __atomic_clear(flag, __ATOMIC_RELEASE);
    }
    bool ok() const { return flag != nullptr; }
};

void scan_dock_extras_once(uintptr_t base, size_t min_va, size_t max_va, ResolvedProfile *prof) {
    if (!prof || min_va + 0x1000u >= max_va) return;

    auto find_pro = [&](uintptr_t va) -> uintptr_t {
        if (va < min_va) return 0;
        const uintptr_t stop = (va > min_va + 600u * 4u) ? (va - 600u * 4u) : min_va;
        for (uintptr_t pva = va;; pva -= 4u) {
            if (*reinterpret_cast<const uint32_t *>(base + pva) == kDartPrologueWord) return pva;
            if (pva <= stop || pva < min_va + 4u) break;
        }
        return 0;
    };
    auto find_bl_unique = [&](uintptr_t target_va) -> uintptr_t {
        if (!target_va) return 0;
        uintptr_t hit = 0;
        int cnt = 0;
        for (uintptr_t va = min_va; va + 4u <= max_va; va += 4u) {
            const uint32_t w = *reinterpret_cast<const uint32_t *>(base + va);
            if ((w & 0xFC000000u) != 0x94000000u) continue;
            const int64_t rel = static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4;
            if (static_cast<int64_t>(va) + rel == static_cast<int64_t>(target_va)) {
                hit = va;
                ++cnt;
            }
        }
        return cnt == 1 ? hit : 0;
    };

    uint32_t hs_pool_w0 = 0, hs_pool_w1 = 0;
    bool have_hs_pool = false;
    if (prof->dock_iconh_va && prof->dock_iconh_va + 8 <= max_va) {
        const uint32_t *hdr = reinterpret_cast<const uint32_t *>(base + prof->dock_iconh_va);
        if ((hdr[0] & 0xFFC003FFu) == 0x91400371u && (hdr[1] & 0xFFC003FFu) == 0xfd400222u) {
            hs_pool_w0 = hdr[0];
            hs_pool_w1 = hdr[1];
            have_hs_pool = true;
        }
    }

    uint32_t gap_pool_w0 = 0, gap_pool_w1 = 0;
    bool have_gap_pool = false;
    const uint32_t dgc_va = prof->dock_grid_cfg_va;
    const bool have_dgc = (dgc_va && dgc_va + 0x70 <= max_va &&
                           *reinterpret_cast<const uint32_t *>(base + dgc_va) == kDartPrologueWord &&
                           match_words(reinterpret_cast<const uint32_t *>(base + dgc_va + 0x58),
                                       kDockGridCfgSig, 5));

    uint8_t hs_cnt = 0, gap_cnt = 0, di_cnt = 0;
    uintptr_t rec_va = 0;
    int rec_hits = 0;
    uintptr_t cit_va = 0;
    uint32_t lsm_off = 0, norm_off = 0, aa_off = 0;
    int cit_hits = 0;
    uintptr_t aa_va = 0, hm_va = 0, gts_va = 0, tap_isreg_va = 0, tap_skip_va = 0;
    int aa_hits = 0, hm_hits = 0, gts_hits = 0, tap_hits = 0;

    // Pass 1: single unified linear scan of .text collecting all Dock / Recent / AllApps / Swipe targets
    for (uintptr_t va = min_va; va + 16u <= max_va; va += 4u) {
        const uint32_t *p = reinterpret_cast<const uint32_t *>(base + va);
        const uint32_t w0 = p[0];

        // dockh_scale
        if (have_hs_pool && va >= min_va + 12u && va + 12u <= max_va && va != prof->dock_iconh_va &&
            w0 == hs_pool_w0 &&
            (p[1] & 0xFFFFFFE0u) == (hs_pool_w1 & 0xFFFFFFE0u) &&
            (p[2] & 0xFFE0FC00u) == 0x1e600800u &&
            p[-3] == 0xb846b001u && p[-2] == 0x8b1c8021u && (p[-1] & 0xFFFFFFE0u) == 0xfc417020u &&
            hs_cnt < 16) {
            prof->dockh_scale_vas[hs_cnt++] = static_cast<uint32_t>(va);
        }

        // dockgap
        if (va >= min_va + 12u && va + 20u <= max_va &&
            p[-3] == 0xb846b001u && p[-2] == 0x8b1c8021u && p[-1] == 0xfc417020u &&
            (w0 & 0xFFC003FFu) == 0x91400371u && (p[1] & 0xFFC003FFu) == 0xfd400221u &&
            p[2] == 0x1e610802u && p[3] == 0x1e601000u && p[4] == 0x1e601841u) {
            if (!have_gap_pool) {
                gap_pool_w0 = w0;
                gap_pool_w1 = p[1];
                have_gap_pool = true;
            }
            if (w0 == gap_pool_w0 && p[1] == gap_pool_w1 && gap_cnt < 32) {
                prof->dockgap_vas[gap_cnt++] = static_cast<uint32_t>(va);
            }
        }

        // dockicon (`bl _dockGridConfig`)
        if (have_dgc && va >= 0x800000u && (w0 & 0xFC000000u) == 0x94000000u) {
            const int64_t rel_call = static_cast<int64_t>(static_cast<int32_t>(w0 << 6) >> 6) * 4;
            if (static_cast<int64_t>(va) + rel_call == static_cast<int64_t>(dgc_va) &&
                p[1] == 0xb846b001u && p[2] == 0x8b1c8021u &&
                (p[3] == 0xfc417020u || p[3] == 0xfc417021u) && di_cnt < 96) {
                prof->dockicon_vas[di_cnt] = static_cast<uint32_t>(va);
                prof->dockicon_is_d1[di_cnt] = (p[3] == 0xfc417021u) ? 1u : 0u;
                ++di_cnt;
            }
        }

        // dockrecent
        if (w0 == 0xb84e7001u && va + 52u <= max_va &&
            p[1] == 0x8b1c8021u && p[2] == 0x37200061u && p[3] == 0xd2800065u && p[4] == 0x14000002u &&
            (p[5] & 0xFFC003FFu) == 0xf84003a5u && (p[6] & 0xFFC003FFu) == 0xf84003a0u &&
            (p[7] & 0xFFC003FFu) == 0xf84003a4u && p[8] == 0xaa0003e1u && p[9] == 0xaa0403e2u &&
            p[10] == 0xaa0503e3u && (p[11] & 0xFFC003FFu) == 0xf80003a5u &&
            (p[5] & 0x001FF000u) == (p[11] & 0x001FF000u) && (p[12] & 0xFC000000u) == 0x94000000u) {
            rec_va = va + 40u;
            ++rec_hits;
        }

        // nodrawerswipe (canInterceptTouch)
        if (w0 == 0xb8457001u && va >= min_va + 48u && va + 192u <= max_va &&
            p[1] == 0x8b1c8021u && p[3] == 0xf9403f40u && (p[4] & 0xFFC003FFu) == 0xf9400000u &&
            p[13] == 0x6b01001fu && (p[14] & 0xFF00001Fu) == 0x54000000u &&
            p[16] == 0xb8457001u && p[17] == 0x8b1c8021u &&
            p[19] == 0xf9403f40u && (p[20] & 0xFFC003FFu) == 0xf9400000u &&
            p[29] == 0x6b01001fu && (p[30] & 0xFF00001Fu) == 0x54000000u) {
            uint32_t cur_lsm = 0;
            for (int back = 2; back <= 11; ++back) {
                if (p[-back] == 0xf9403f40u && (p[-back + 1] & 0xFFC003FFu) == 0xf9400000u) {
                    cur_lsm = ((p[-back + 1] >> 10) & 0xFFFu) * 8u;
                    break;
                }
            }
            if (cur_lsm) {
                lsm_off = cur_lsm;
                norm_off = ((p[4] >> 10) & 0xFFFu) * 8u;
                aa_off = ((p[20] >> 10) & 0xFFFu) * 8u;
                cit_va = va + 14u * 4u;
                ++cit_hits;
            }
        }

        // allapps_icon_factory
        if (w0 == 0xd289c4c0u && va + 128u <= max_va) {
            for (int k = 1; k < 32; ++k) {
                if (p[k] == 0xd280fb02u) { aa_va = find_pro(va); ++aa_hits; break; }
            }
        }
        // home_icon_factory
        if (w0 == 0xd289c540u && va + 160u <= max_va) {
            for (int k = 1; k < 40; ++k) {
                if (p[k] == 0xd280fb80u) { hm_va = find_pro(va); ++hm_hits; break; }
            }
        }
        // goToState
        if (w0 == 0xa9bf79fdu && va + 192u <= max_va && p[1] == 0xaa0f03fdu &&
            p[3] == 0xf81f83a1u && p[4] == 0xf81f03a2u && p[5] == 0xf81e83a3u &&
            p[6] == 0xd2800021u && (p[7] & 0xFC000000u) == 0x94000000u &&
            p[8] == 0xaa0003e1u && p[9] == 0xf85f03a0u && p[11] == 0xb800f020u) {
            for (int k = 12; k < 48; ++k) {
                if (p[k] == 0xb8457022u) { gts_va = va; ++gts_hits; break; }
            }
        }
        // onAllAppsIconTap
        if ((w0 & 0xFFC003FFu) == 0x91400370u && va + 240u <= max_va &&
            (p[1] & 0xFFC003FFu) == 0xf9400210u && p[2] == 0xf90001f0u && p[3] == 0xf9402b64u &&
            (p[4] & 0xFC000000u) == 0x94000000u && p[5] == 0x372002c0u &&
            p[29] == 0xaa1603e2u && p[32] == 0xaa0003e2u && p[33] == 0xf9403b64u) {
            tap_isreg_va = va + 4u * 4u;
            tap_skip_va = va + 27u * 4u;
            ++tap_hits;
        }
    }

    prof->dockh_scale_count = hs_cnt;
    prof->dockgap_count = gap_cnt;
    prof->dockicon_count = di_cnt;
    prof->dock_recent_va = (rec_hits == 1) ? static_cast<uint32_t>(rec_va) : 0u;
    if (cit_hits == 1) {
        prof->cit_beq_va = static_cast<uint32_t>(cit_va);
        prof->static_lsm_off = lsm_off;
        prof->static_state_normal_off = norm_off;
        prof->static_state_allapps_off = aa_off;
    }
    if (aa_hits == 1) prof->aa_factory_va = static_cast<uint32_t>(aa_va);
    if (hm_hits == 1 && hm_va) {
        prof->home_factory_va = static_cast<uint32_t>(hm_va);
        const uintptr_t hcall = find_bl_unique(hm_va);
        const uintptr_t rg_fn = find_pro(hcall);
        uintptr_t rg_tbnz = 0;
        int rg_tbnz_hits = 0;
        if (rg_fn && hcall > rg_fn) {
            for (uintptr_t va = rg_fn; va < hcall; va += 4u) {
                if ((*reinterpret_cast<const uint32_t *>(base + va) & 0xFFF8001Fu) == 0x37200000u) {
                    rg_tbnz = va;
                    ++rg_tbnz_hits;
                }
            }
        }
        const uintptr_t rg_call = find_bl_unique(rg_fn);
        const uintptr_t asm_tbnz = (rg_call > min_va + 20u) ? (rg_call - 20u) : 0;
        const bool asm_ok = asm_tbnz &&
            ((*reinterpret_cast<const uint32_t *>(base + asm_tbnz) & 0xFFF8001Fu) == 0x37200000u);
        if (hcall && rg_tbnz_hits == 1 && asm_ok) {
            prof->home_call_va = static_cast<uint32_t>(hcall);
            prof->rg_tbnz_va = static_cast<uint32_t>(rg_tbnz);
            prof->asm_tbnz_va = static_cast<uint32_t>(asm_tbnz);
        }
    }
    if (gts_hits == 1) prof->goto_state_va = static_cast<uint32_t>(gts_va);
    if (tap_hits == 1) {
        prof->tap_isreg_call_va = static_cast<uint32_t>(tap_isreg_va);
        prof->tap_skip_va = static_cast<uint32_t>(tap_skip_va);
    }
    prof->dock_extras_scanned = 1u;
}

void install_dart_census() {
    static int census_busy = 0;
    CensusGuard guard(&census_busy);
    if (!guard.ok()) return;
    if (__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE)) return;

    struct timespec tc0{};
    clock_gettime(CLOCK_MONOTONIC, &tc0);

    ImageBaseCtx ctx{};
    dl_iterate_phdr(find_libapp_cb, &ctx);
    if (ctx.count == 0) return;

    uintptr_t bases[4] = {};
    size_t min_vas[4] = {};
    size_t max_vas[4] = {};
    int base_count = 0;
    const DartProfile *matched = nullptr;
    for (int i = 0; i < ctx.count && i < 4; ++i) {
        const DartProfile *prof = match_dart_profile(ctx.bases[i], ctx.max_exec_va[i]);
        if (prof) {
            if (!matched) matched = prof;
            if (prof == matched) {
                bases[base_count] = ctx.bases[i];
                min_vas[base_count] = ctx.min_exec_va[i];
                max_vas[base_count] = ctx.max_exec_va[i];
                ++base_count;
                g_max_exec_va = ctx.max_exec_va[i];
            }
        }
    }

    if (matched) {
        g_active_profile = matched;
        snprintf(g_profile_name, sizeof(g_profile_name), "%s", matched->name);
        populate_resolved_from_static(*matched, &g_resolved);
        const uint8_t *exec_ptr = reinterpret_cast<const uint8_t *>(bases[0] + min_vas[0]);
        const size_t exec_sz = max_vas[0] > min_vas[0] ? (max_vas[0] - min_vas[0]) : 0;
        ResolvedProfile scanned{};
        bool has_scan = load_va_cache(exec_ptr, exec_sz, &scanned);
        if (!has_scan) {
            has_scan = scan_libapp_profile(exec_ptr, exec_sz, static_cast<uint32_t>(min_vas[0]),
                                           &scanned);
        }
        if (has_scan) {
            if (!g_resolved.calc_hmargin_va) g_resolved.calc_hmargin_va = scanned.calc_hmargin_va;
            if (!g_resolved.static_model_mgr_off)
                g_resolved.static_model_mgr_off = scanned.static_model_mgr_off;
            if (!g_resolved.static_state_mgr_off)
                g_resolved.static_state_mgr_off = scanned.static_state_mgr_off;
            if (!g_resolved.static_grid_ctrl_off)
                g_resolved.static_grid_ctrl_off = scanned.static_grid_ctrl_off;
            if (!g_resolved.static_ws_ctrl_off)
                g_resolved.static_ws_ctrl_off = scanned.static_ws_ctrl_off;
            if (!g_resolved.static_model_proc_off)
                g_resolved.static_model_proc_off = scanned.static_model_proc_off;
            if (!g_resolved.get_db_orient_key_va)
                g_resolved.get_db_orient_key_va = scanned.get_db_orient_key_va;
            if (!g_resolved.save_db_orient_va)
                g_resolved.save_db_orient_va = scanned.save_db_orient_va;
            if (!g_resolved.load_data_va)
                g_resolved.load_data_va = scanned.load_data_va;
            if (!g_resolved.hidearrow_va) g_resolved.hidearrow_va = scanned.hidearrow_va;
            if (!g_resolved.dock_radius_va) g_resolved.dock_radius_va = scanned.dock_radius_va;
            if (!g_resolved.screen_mb_va) g_resolved.screen_mb_va = scanned.screen_mb_va;
            if (!g_resolved.dot_size_va[0]) g_resolved.dot_size_va[0] = scanned.dot_size_va[0];
            if (!g_resolved.dot_size_va[1]) g_resolved.dot_size_va[1] = scanned.dot_size_va[1];
            g_resolved.w500_pool_off = scanned.w500_pool_off;
            g_resolved.w600_pool_off = scanned.w600_pool_off;
            g_resolved.w700_pool_off = scanned.w700_pool_off;
            g_resolved.misans_pool_off = scanned.misans_pool_off;
            g_resolved.stock_wt_pool_off = scanned.stock_wt_pool_off;
            g_resolved.stock_ff_pool_off = scanned.stock_ff_pool_off;
            g_resolved.label_site_count = scanned.label_site_count;
            memcpy(g_resolved.label_sites, scanned.label_sites, sizeof(g_resolved.label_sites));
            if (scanned.dock_extras_scanned) {
                g_resolved.dock_extras_scanned = scanned.dock_extras_scanned;
                g_resolved.dockh_scale_count = scanned.dockh_scale_count;
                g_resolved.dockgap_count = scanned.dockgap_count;
                g_resolved.dockicon_count = scanned.dockicon_count;
                memcpy(g_resolved.dockh_scale_vas, scanned.dockh_scale_vas, sizeof(g_resolved.dockh_scale_vas));
                memcpy(g_resolved.dockgap_vas, scanned.dockgap_vas, sizeof(g_resolved.dockgap_vas));
                memcpy(g_resolved.dockicon_vas, scanned.dockicon_vas, sizeof(g_resolved.dockicon_vas));
                memcpy(g_resolved.dockicon_is_d1, scanned.dockicon_is_d1, sizeof(g_resolved.dockicon_is_d1));
                g_resolved.dock_recent_va = scanned.dock_recent_va;
                g_resolved.cit_beq_va = scanned.cit_beq_va;
                g_resolved.static_lsm_off = scanned.static_lsm_off;
                g_resolved.static_state_normal_off = scanned.static_state_normal_off;
                g_resolved.static_state_allapps_off = scanned.static_state_allapps_off;
                g_resolved.aa_factory_va = scanned.aa_factory_va;
                g_resolved.home_factory_va = scanned.home_factory_va;
                g_resolved.home_call_va = scanned.home_call_va;
                g_resolved.rg_tbnz_va = scanned.rg_tbnz_va;
                g_resolved.asm_tbnz_va = scanned.asm_tbnz_va;
                g_resolved.goto_state_va = scanned.goto_state_va;
                g_resolved.tap_isreg_call_va = scanned.tap_isreg_call_va;
                g_resolved.tap_skip_va = scanned.tap_skip_va;
            }
        }
        if (!g_resolved.dock_extras_scanned) {
            scan_dock_extras_once(bases[0], min_vas[0], max_vas[0], &g_resolved);
            save_va_cache(exec_ptr, exec_sz, g_resolved);
        }
    } else {
        // Zero-maintenance fallback: auto-scan unknown libapp.so (with on-disk cache)
        const uint8_t *exec_ptr =
            reinterpret_cast<const uint8_t *>(ctx.bases[0] + ctx.min_exec_va[0]);
        const size_t exec_sz =
            ctx.max_exec_va[0] > ctx.min_exec_va[0] ? (ctx.max_exec_va[0] - ctx.min_exec_va[0]) : 0;
        bool ok = load_va_cache(exec_ptr, exec_sz, &g_resolved);
        const char *how = "cache";
        if (!ok) {
            ok = scan_libapp_profile(exec_ptr, exec_sz, static_cast<uint32_t>(ctx.min_exec_va[0]),
                                     &g_resolved);
            if (ok) {
                how = "auto-scan";
            }
        }
        if (!ok) {
            logf("dart census: auto-scan failed on unknown libapp.so");
            return;
        }
        bases[0] = ctx.bases[0];
        min_vas[0] = ctx.min_exec_va[0];
        max_vas[0] = ctx.max_exec_va[0];
        base_count = 1;
        g_max_exec_va = ctx.max_exec_va[0];
        if (!g_resolved.dock_extras_scanned) {
            scan_dock_extras_once(bases[0], min_vas[0], max_vas[0], &g_resolved);
            save_va_cache(exec_ptr, exec_sz, g_resolved);
        }
        snprintf(g_profile_name, sizeof(g_profile_name), "auto(%s)", how);
    }

    logf("dart census: matched profile %s base=%p labels=%d getkey=%#x savedb=%#x",
         g_profile_name, reinterpret_cast<void *>(bases[0]), g_resolved.label_site_count,
         g_resolved.get_db_orient_key_va, g_resolved.save_db_orient_va);
    flog("dart census: matched profile %s base=%p labels=%d getkey=%#x savedb=%#x\n",
         g_profile_name, reinterpret_cast<void *>(bases[0]), g_resolved.label_site_count,
         g_resolved.get_db_orient_key_va, g_resolved.save_db_orient_va);
    init_config_from_props();

    if (!ensure_dart_island()) return;

    for (int b = 0; b < base_count; ++b) {
        if (g_snap_en && (g_icon_en || g_p_icon_en)) install_snap_splice(bases[b]);
        if (g_toppad_en || g_p_toppad_en) install_toppad_splice(bases[b]);
        if (g_labelsz_en) install_labelsz_splices(bases[b]);
        if (g_labelwt_weight > 0) install_labelwt_patches(bases[b]);
        if (g_orient_noreflow_en) install_orient_noreflow_patch(bases[b]);
        install_indspace_patch(bases[b]);
        install_hidearrow_patch(bases[b]);
        install_dockradius_patch(bases[b]);
        install_dotsize_patch(bases[b]);
        install_screen_mb_splice(bases[b]);
        install_rowcol_patches(bases[b]);
        install_dockheight_scale_patches(bases[b], min_vas[b], max_vas[b]);
        install_dockgap_patches(bases[b], min_vas[b], max_vas[b]);
        install_dockicon_patches(bases[b], min_vas[b], max_vas[b]);
        install_dockrecent_patch(bases[b], min_vas[b], max_vas[b]);
        if (!g_static_state_mgr_off) g_static_state_mgr_off = g_resolved.static_state_mgr_off;
        install_dockallapps_and_swipe_patches(bases[b], min_vas[b], max_vas[b]);
        install_pdock_splices(bases[b]);
        if (g_split_en) {
            install_orient_reload_splice(bases[b]);
            if (!g_static_state_mgr_off) g_static_state_mgr_off = g_resolved.static_state_mgr_off;
            if (!g_static_grid_ctrl_off) g_static_grid_ctrl_off = g_resolved.static_grid_ctrl_off;
            if (g_resolved.load_data_va) {
                void *ld_target = reinterpret_cast<void *>(bases[b] + g_resolved.load_data_va);
                if (*reinterpret_cast<const uint32_t *>(ld_target) == kDartPrologueWord) {
                    void *original = nullptr;
                    if (dart_clone_hook(ld_target, reinterpret_cast<void *>(hc_load_data_entry),
                                        &original, "LauncherModelManager.loadData") &&
                        !g_load_data_orig) {
                        g_load_data_orig = original;
                    }
                }
            }
        }

        if (g_cfg_en && g_resolved.build_children_va) {
            void *target = reinterpret_cast<void *>(bases[b] + g_resolved.build_children_va);
            const uint32_t word = *reinterpret_cast<const uint32_t *>(target);
            if (word == kDartPrologueWord) {
                void *original = nullptr;
                if (dart_clone_hook(target, reinterpret_cast<void *>(hc_build_children_entry),
                                    &original, "CellLayout._buildChildren") &&
                    !g_build_children_orig) {
                    g_build_children_orig = original;
                }
            }
        }
    }

    if (g_split_en || g_orient_noreflow_en) install_launcher_db_orient_patch();

    struct timespec tc1{};
    clock_gettime(CLOCK_MONOTONIC, &tc1);
    const double census_ms =
        (static_cast<double>(tc1.tv_sec - tc0.tv_sec) * 1000.0) +
        (static_cast<double>(tc1.tv_nsec - tc0.tv_nsec) / 1000000.0);
    logf("dart census done in %.2f ms (cached_extras=%u)",
         census_ms, static_cast<unsigned>(g_resolved.dock_extras_scanned));
    flog("dart census done in %.2f ms (cached_extras=%u)\n",
         census_ms, static_cast<unsigned>(g_resolved.dock_extras_scanned));

    __atomic_store_n(&g_hooks_base, bases[0], __ATOMIC_RELEASE);
}

void startup_worker() {
    for (int i = 0; i < 400 && !__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE); ++i) {
        usleep(5000);
    }
    usleep(2000000);
    logf("ready profile=%s land=%llu top=%.2f(%llu/%llu) port=%llu ptop=%.2f(%llu) "
         "labelsz=%.2f(%llu/%llu) labelwt=%llu/%llu ind=%llu hidearrow=%llu hidegesture=%llu/%llu "
         "dockrad=%llu dotsize=%llu "
         "rowcol=%llu orient=%llu db_noreflow=%llu snap=%llu/%llu(%.2f) dock=%llu/%llu ldockh=%llu "
         "scrmb=%llu pdock=%llu/%llu/%llu dockgap=%llu/%llu dockhscale=%llu/%llu dockrecent=%llu/%llu "
         "allapps=%llu/%llu/%llu noswipe=%llu norelay=%llu",
         g_profile_name,
         g_cfg_patches, g_toppad_last, g_toppad_hits, g_toppad_applied,
         g_p_patches, g_p_toppad_last, g_p_toppad_applied,
         g_labelsz_last, g_labelsz_hits, g_labelsz_applied,
         g_labelwt_patches, g_labelff_patches,
         g_indspace_patches, g_hidearrow_patches, g_hidegesture_applied, g_hidegesture_hits,
         g_dockradius_patches, g_dotsize_patches,
         g_rowcol_patches, g_orient_noreflow_patches,
         g_db_noreflow_patches,
         g_snap_applied, g_snap_hits, g_snap_last,
         g_dockicon_sites, g_dockicon_hits, g_l_dockh_hits, g_screen_mb_hits,
         g_p_dockh_hits, g_p_dock_hmargin_hits, g_p_dock_minh_hits,
         g_dockgap_patches, g_dockgap_hits, g_dockh_scale_patches, g_dockh_scale_hits,
         g_dockrecent_patches, g_dockrecent_hits,
         g_dockallapps_patches, g_dockallapps_hits, g_allapps_tap_hits, g_nodrawerswipe_patches,
         g_norelay_patches);
    flog("ready profile=%s land=%llu top=%.2f(%llu/%llu) port=%llu ptop=%.2f(%llu) "
         "labelsz=%.2f(%llu/%llu) labelwt=%llu/%llu ind=%llu hidearrow=%llu hidegesture=%llu/%llu "
         "dockrad=%llu dotsize=%llu "
         "rowcol=%llu orient=%llu db_noreflow=%llu snap=%llu/%llu(%.2f) dock=%llu/%llu ldockh=%llu "
         "scrmb=%llu pdock=%llu/%llu/%llu dockgap=%llu/%llu dockhscale=%llu/%llu dockrecent=%llu/%llu "
         "allapps=%llu/%llu/%llu noswipe=%llu norelay=%llu\n",
         g_profile_name,
         g_cfg_patches, g_toppad_last, g_toppad_hits, g_toppad_applied,
         g_p_patches, g_p_toppad_last, g_p_toppad_applied,
         g_labelsz_last, g_labelsz_hits, g_labelsz_applied,
         g_labelwt_patches, g_labelff_patches,
         g_indspace_patches, g_hidearrow_patches, g_hidegesture_applied, g_hidegesture_hits,
         g_dockradius_patches, g_dotsize_patches,
         g_rowcol_patches, g_orient_noreflow_patches,
         g_db_noreflow_patches,
         g_snap_applied, g_snap_hits, g_snap_last,
         g_dockicon_sites, g_dockicon_hits, g_l_dockh_hits, g_screen_mb_hits,
         g_p_dockh_hits, g_p_dock_hmargin_hits, g_p_dock_minh_hits,
         g_dockgap_patches, g_dockgap_hits, g_dockh_scale_patches, g_dockh_scale_hits,
         g_dockrecent_patches, g_dockrecent_hits,
         g_dockallapps_patches, g_dockallapps_hits, g_allapps_tap_hits, g_nodrawerswipe_patches,
         g_norelay_patches);
}

static bool prop_is_zero(const char *dbg, const char *persist) {
    char v[PROP_VALUE_MAX] = {};
    if (__system_property_get(dbg, v) > 0) return v[0] == '0';
    if (persist && __system_property_get(persist, v) > 0) return v[0] == '0';
    return false;
}

void on_app_specialized(const ZnHyosAppSpecializeArgs *args) {
    if (!args || !args->package_name || strcmp(args->package_name, "com.miui.home") != 0) {
        return;
    }
    open_log_fd();
    if (prop_is_zero("debug.kpad.suite.en", "persist.kpad.suite.en")) {
        flog("disabled by debug/persist.kpad.suite.en=0\n");
        return;
    }
    if (prop_is_zero("debug.kpad.grid.en", "persist.kpad.grid.en")) {
        flog("disabled by debug/persist.kpad.grid.en=0\n");
        return;
    }
    char fver[PROP_VALUE_MAX] = {}, fready[PROP_VALUE_MAX] = {};
    char gver[PROP_VALUE_MAX] = {}, sver[PROP_VALUE_MAX] = {}, wver[PROP_VALUE_MAX] = {};
    __system_property_get("debug.kpad.suite.fonts", fver);
    __system_property_get("debug.kpad.fonts.ready", fready);
    __system_property_get("debug.kpad.suite.glass", gver);
    __system_property_get("debug.kpad.suite.statusbar", sver);
    __system_property_get("debug.kpad.suite.wallpaper", wver);
    flog("specialized pkg=%s pid=%d suite(fonts=%s[%s] glass=%s sb=%s wp=%s)\n",
         args->package_name, getpid(),
         fver[0] ? fver : "-", fready[0] ? fready : "0",
         gver[0] ? gver : "-", sver[0] ? sver : "-", wver[0] ? wver : "-");
    logf("suite(fonts=%s[%s] glass=%s sb=%s wp=%s)",
         fver[0] ? fver : "-", fready[0] ? fready : "0",
         gver[0] ? gver : "-", sver[0] ? sver : "-", wver[0] ? wver : "-");

    install_hidegesture_hook();

    char census_now[PROP_VALUE_MAX] = {};
    const bool census_wanted =
        __system_property_get("debug.kpad.dartcensus", census_now) <= 0 || census_now[0] != '0';
    if (census_wanted) {
        install_dart_census();
        if (!__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE)) {
            std::thread([] {
                for (int i = 0; i < 4000 && !__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE); ++i) {
                    install_dart_census();
                    if (__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE)) break;
                    usleep(500);
                }
            }).detach();
        }
    }

    std::thread(startup_worker).detach();
}

const ZygiskNextHyosModule kHyosModule = {
    ZYGISK_NEXT_HYOS_API_VERSION,
    on_app_specialized,
};

void on_module_loaded(void *, const ZygiskNextAPI *api) {
    memcpy(&g_api, api, sizeof(ZygiskNextAPI));
    const ZygiskNextRuntime *runtime = api->getRuntime ? api->getRuntime() : nullptr;
    if (!runtime || runtime->type != ZN_RUNTIME_HYOS ||
        runtime->api_version < ZYGISK_NEXT_HYOS_API_VERSION) {
        return;
    }
    runtime->registerModule(&kHyosModule);
}

enum HotSwapPhase {
    kPhaseIdle = 0,
    kPhaseAddScreens,
    kPhaseAddScreenCommit,
    kPhaseReorderAfterAdd,
    kPhaseMutateAndQueueMoves,
    kPhaseCopyMoves,
    kPhaseRefreshRx,
    kPhaseUpdateOccupied,
    kPhaseRebuildRegion1,
    kPhaseRemoveScreens,
    kPhaseFinalRebuildRegion,
    kPhaseGetOrientKey,
    kPhaseSaveOrientPref,
    kPhaseDone,
    kPhaseColdSyncKey,
    kPhaseColdSyncSave,
};

struct MoveTask {
    int64_t item_id;
    int64_t dst_screen_id;
};

struct HotSwapState {
    HotSwapPhase phase = kPhaseIdle;
    struct timespec t0{};
    std::vector<KpadSwapScreen> missing_screens;
    size_t add_idx = 0;
    bool added_any = false;
    std::vector<MoveTask> move_queue;
    size_t move_idx = 0;
    std::vector<int64_t> refresh_screen_ids;
    size_t refresh_idx = 0;
    size_t occupied_idx = 0;
    std::vector<int64_t> obsolete_screen_ids;
    size_t remove_idx = 0;
    int64_t pending_sync_cols = 0;
    bool cold_pref_synced = false;

    void reset() {
        phase = kPhaseIdle;
        missing_screens.clear();
        add_idx = 0;
        added_any = false;
        move_queue.clear();
        move_idx = 0;
        refresh_screen_ids.clear();
        refresh_idx = 0;
        occupied_idx = 0;
        obsolete_screen_ids.clear();
        remove_idx = 0;
    }
};

HotSwapState g_hs;

} // namespace

extern "C" void kpad_pre_load_data(uint64_t x26, uint64_t x28) {
    if (!g_split_en || x26 <= 0x10000) return;
    auto is_bad = [](uint64_t p) -> bool { return p < 0x10000 || (p & 1u) != 0; };
    auto decompress = [&](uint32_t low) -> uint64_t {
        if (low == 0) return 0;
        return (x28 << 32) | static_cast<uint64_t>(low);
    };
    auto r32 = [](uint64_t p, int off) -> uint32_t {
        return *reinterpret_cast<const uint32_t *>(p + off);
    };
    auto r64 = [](uint64_t p, int off) -> int64_t {
        return *reinterpret_cast<const int64_t *>(p + off);
    };
    auto rptr = [&](uint64_t p, int off) -> uint64_t { return decompress(r32(p, off)); };

    const uint64_t statics = *reinterpret_cast<const uint64_t *>(x26 + 0x78);
    if (statics < 0x10000) return;
    const uint64_t state_mgr = g_static_state_mgr_off
                                   ? *reinterpret_cast<const uint64_t *>(statics + g_static_state_mgr_off)
                                   : 0;
    const uint64_t grid_ctrl = g_static_grid_ctrl_off
                                   ? *reinterpret_cast<const uint64_t *>(statics + g_static_grid_ctrl_off)
                                   : 0;
    if (is_bad(state_mgr) || is_bad(grid_ctrl)) return;

    const uint64_t mode_rx = rptr(state_mgr, 0x6f);
    if (is_bad(mode_rx)) return;
    const uint64_t mode_obj = rptr(mode_rx, 0x13);
    if (is_bad(mode_obj)) return;
    const int64_t mode_idx = r64(mode_obj, 0x07);

    const uint64_t cfg_rx = rptr(grid_ctrl, 0x2f);
    if (is_bad(cfg_rx)) return;
    const uint64_t cfg_obj = rptr(cfg_rx, 0x13);
    if (is_bad(cfg_obj)) return;
    const int64_t new_cols = r64(cfg_obj, 0x1b);

    if (new_cols == 4 || new_cols == 5 || new_cols == 6) {
        kpad_split_pre_load(new_cols, mode_idx);
    }
}

extern "C" void kpad_orient_dispatch(DartRegs *regs, HotSwapCall *out) {
    memset(out, 0, sizeof(*out));
    out->action = kHsReturnNormal;

    const uint64_t heap_base = regs->x28 << 32;
    const uint32_t null_w = static_cast<uint32_t>(regs->x22);
    const uint32_t sentinel_w =
        (regs->x27 > 0x10000) ? *reinterpret_cast<const uint32_t *>(regs->x27 + 0x40) : 0;

    auto decompress = [&](uint32_t w) -> uint64_t { return heap_base | static_cast<uint64_t>(w); };
    auto is_bad = [&](uint64_t p) -> bool {
        if (p < 0x10000) return true;
        const uint32_t w = static_cast<uint32_t>(p);
        return w == null_w || (sentinel_w && w == sentinel_w);
    };
    auto r32 = [](uint64_t p, int off) -> uint32_t {
        return *reinterpret_cast<const uint32_t *>(p + off);
    };
    auto r64 = [](uint64_t p, int off) -> int64_t {
        return *reinterpret_cast<const int64_t *>(p + off);
    };
    auto w64 = [](uint64_t p, int off, int64_t v) {
        *reinterpret_cast<int64_t *>(p + off) = v;
    };
    auto rptr = [&](uint64_t p, int off) -> uint64_t { return decompress(r32(p, off)); };

    const uint64_t statics = (regs->x26 > 0x10000)
                                 ? *reinterpret_cast<const uint64_t *>(regs->x26 + 0x78)
                                 : 0;
    if (statics < 0x10000) {
        g_hs.reset();
        return;
    }
    auto get_static = [&](uint32_t off) -> uint64_t {
        return off ? *reinterpret_cast<const uint64_t *>(statics + off) : 0;
    };

    struct ScreenView {
        uint64_t screen_obj;
        int64_t screen_id;
        uint64_t cell_ctrl;
        uint64_t items_rx;
        uint64_t items_list;
        uint64_t items_data;
        int32_t items_len;
    };

    auto read_screens = [&](uint64_t ws, std::vector<ScreenView> *sv_out) -> bool {
        sv_out->clear();
        if (is_bad(ws)) return false;
        const uint64_t scr_rx = rptr(ws, 0x37);
        if (is_bad(scr_rx)) return false;
        const uint64_t scr_list = rptr(scr_rx, 0x0f);
        if (is_bad(scr_list)) return false;
        const int32_t slen = static_cast<int32_t>(r32(scr_list, 0x0b)) >> 1;
        const uint64_t sdata = rptr(scr_list, 0x0f);
        if (slen <= 0 || slen > 64 || is_bad(sdata)) return false;

        for (int32_t i = 0; i < slen; ++i) {
            const uint64_t scr = rptr(sdata, 0x0f + i * 4);
            if (is_bad(scr)) continue;
            const int64_t sid = r64(scr, 0x07);
            const uint64_t cc = rptr(scr, 0x1b);
            if (is_bad(cc)) return false;
            const uint64_t irx = rptr(cc, 0x67);
            if (is_bad(irx)) return false;
            const uint64_t ilist = rptr(irx, 0x0f);
            if (is_bad(ilist)) return false;
            const int32_t ilen = static_cast<int32_t>(r32(ilist, 0x0b)) >> 1;
            const uint64_t idata = rptr(ilist, 0x0f);
            if (ilen < 0 || ilen > 1024 || is_bad(idata)) return false;
            sv_out->push_back({scr, sid, cc, irx, ilist, idata, ilen});
        }
        return !sv_out->empty();
    };

    // Entry point when not already inside a hot-swap coroutine.
    if (g_hs.phase == kPhaseIdle) {
        const uint64_t model_mgr = get_static(g_static_model_mgr_off);
        const uint64_t state_mgr = get_static(g_static_state_mgr_off);
        const uint64_t grid_ctrl = get_static(g_static_grid_ctrl_off);
        if (is_bad(model_mgr) || is_bad(state_mgr) || is_bad(grid_ctrl)) return;

        const uint64_t mode_rx = rptr(state_mgr, 0x6f);
        if (is_bad(mode_rx)) return;
        const uint64_t mode_obj = rptr(mode_rx, 0x13);
        if (is_bad(mode_obj)) return;
        const int64_t mode_idx = r64(mode_obj, 0x07);
        const uint64_t mode_str = rptr(mode_obj, 0x0f);
        if (is_bad(mode_str)) return;

        const uint64_t cfg_rx = rptr(grid_ctrl, 0x2f);
        if (is_bad(cfg_rx)) return;
        const uint64_t cfg_obj = rptr(cfg_rx, 0x13);
        if (is_bad(cfg_obj)) return;
        const int64_t new_cols = r64(cfg_obj, 0x1b);

        const uint64_t ws_pre = get_static(g_static_ws_ctrl_off);
        KpadLiveSnapshot mem_snap{};
        bool has_snap = false;
        std::vector<ScreenView> pre_svs;
        if (!is_bad(ws_pre) && read_screens(ws_pre, &pre_svs) && pre_svs.size() <= 32) {
            mem_snap.screen_count = static_cast<int>(pre_svs.size());
            for (size_t i = 0; i < pre_svs.size(); ++i) {
                const auto &sv = pre_svs[i];
                mem_snap.screens[i] = {sv.screen_id, r64(sv.screen_obj, 0x0f),
                                       r64(sv.cell_ctrl, 0x2f)};
                for (int32_t j = 0; j < sv.items_len; ++j) {
                    const uint64_t ci = rptr(sv.items_data, 0x0f + j * 4);
                    if (is_bad(ci)) continue;
                    const uint64_t im = rptr(ci, 0x07);
                    if (is_bad(im)) continue;
                    if (r64(im, 0x47) == -100 && mem_snap.item_count < 512) {
                        mem_snap.items[mem_snap.item_count++] = {
                            r64(im, 0x07), sv.screen_id, r64(im, 0x37),
                            r64(im, 0x3f), r64(im, 0x1f), r64(im, 0x27)};
                    }
                }
            }
            has_snap = true;
        }

        if (kpad_split_on_orient(new_cols, mode_idx, has_snap ? &mem_snap : nullptr) == 0) {
            if (!g_hs.cold_pref_synced && (new_cols == 4 || new_cols == 5 || new_cols == 6)) {
                g_hs.cold_pref_synced = true;
                if (g_get_db_orient_key_addr && g_save_db_orient_addr) {
                    g_hs.pending_sync_cols = new_cols;
                    g_hs.phase = kPhaseColdSyncKey;
                    out->action = kHsCallDart;
                    out->target = g_get_db_orient_key_addr;
                    out->x1 = grid_ctrl;
                } else {
                    kpad_split_sync_pref_xml(mode_idx, new_cols != 6);
                }
            }
            return;
        }

        auto fallback = [&](const char *why) {
            if (why) logf("split: hotswap fallback (%s) -> onLauncherModeChange", why);
            kpad_split_sync_pref_xml(mode_idx, new_cols != 6);
            g_hs.reset();
            out->action = kHsFallbackReload;
            out->target = g_on_mode_change_addr;
            out->x1 = model_mgr;
            out->x2 = mode_str;
        };

        if (!g_rotswap_en || !g_hotswap_ready) {
            fallback(!g_rotswap_en ? "disabled" : "not_ready");
            return;
        }

    const KpadSwapPlan *plan = kpad_split_get_last_plan();
        if (!plan) {
            fallback("no_plan");
            return;
        }

        const uint64_t ws = get_static(g_static_ws_ctrl_off);
        const uint64_t proc = get_static(g_static_model_proc_off);
        if (is_bad(ws) || is_bad(proc)) {
            fallback("null_singleton");
            return;
        }

        std::vector<ScreenView> svs;
        if (!read_screens(ws, &svs)) {
            fallback("read_screens_failed");
            return;
        }

        std::unordered_set<int64_t> mem_ids;
        std::unordered_set<int64_t> mem_screen_ids;
        for (const auto &sv : svs) {
            mem_screen_ids.insert(sv.screen_id);
            for (int32_t j = 0; j < sv.items_len; ++j) {
                const uint64_t ci = rptr(sv.items_data, 0x0f + j * 4);
                if (is_bad(ci)) continue;
                const uint64_t im = rptr(ci, 0x07);
                if (is_bad(im)) continue;
                if (r64(im, 0x47) == -100) {
                    mem_ids.insert(r64(im, 0x07));
                }
            }
        }
        if (static_cast<int>(mem_ids.size()) != plan->item_count) {
            logf("split: hotswap fallback (mem=%zu plan=%d) -> onLauncherModeChange",
                 mem_ids.size(), plan->item_count);
            fallback(nullptr);
            return;
        }
        for (int i = 0; i < plan->item_count; ++i) {
            if (mem_ids.find(plan->items[i].id) == mem_ids.end()) {
                logf("split: hotswap fallback (missing item %lld) -> onLauncherModeChange",
                     static_cast<long long>(plan->items[i].id));
                fallback(nullptr);
                return;
            }
        }

        g_hs.reset();
        clock_gettime(CLOCK_MONOTONIC, &g_hs.t0);
        std::unordered_set<int64_t> plan_screen_ids;
        for (int i = 0; i < plan->screen_count; ++i) {
            plan_screen_ids.insert(plan->screens[i].id);
            if (mem_screen_ids.find(plan->screens[i].id) == mem_screen_ids.end()) {
                g_hs.missing_screens.push_back(plan->screens[i]);
            }
        }
        for (const auto &sv : svs) {
            if (plan_screen_ids.find(sv.screen_id) == plan_screen_ids.end()) {
                g_hs.obsolete_screen_ids.push_back(sv.screen_id);
            }
        }
        std::reverse(g_hs.obsolete_screen_ids.begin(), g_hs.obsolete_screen_ids.end());
        g_hs.phase = kPhaseAddScreens;
    }

    if (g_hs.phase == kPhaseColdSyncKey) {
        const uint64_t pre_key = regs->x0;
        const uint64_t grid_ctrl = get_static(g_static_grid_ctrl_off);
        if (!is_bad(pre_key) && !is_bad(grid_ctrl) && g_save_db_orient_addr) {
            g_hs.phase = kPhaseColdSyncSave;
            out->action = kHsCallDart;
            out->target = g_save_db_orient_addr;
            out->x1 = grid_ctrl;
            out->x2 = pre_key;
            out->x3 = (g_hs.pending_sync_cols == 6) ? 6ULL : 4ULL;
            return;
        }
        g_hs.phase = kPhaseIdle;
        return;
    }
    if (g_hs.phase == kPhaseColdSyncSave) {
        logf("split: cold-start synced db orient pref (cols=%lld)",
             static_cast<long long>(g_hs.pending_sync_cols));
        g_hs.phase = kPhaseIdle;
        return;
    }

    const KpadSwapPlan *plan = kpad_split_get_last_plan();
    const uint64_t ws = get_static(g_static_ws_ctrl_off);
    const uint64_t proc = get_static(g_static_model_proc_off);
    if (!plan || is_bad(ws) || is_bad(proc)) {
        g_hs.reset();
        return;
    }

    while (true) {
        switch (g_hs.phase) {
        case kPhaseAddScreens: {
            if (g_hs.add_idx < g_hs.missing_screens.size()) {
                const auto &scr = g_hs.missing_screens[g_hs.add_idx];
                out->action = kHsCallDart;
                out->target = g_ws_gen_empty_screen_addr;
                out->x1 = ws;
                out->x2 = static_cast<uint64_t>(scr.id);
                out->x3 = static_cast<uint64_t>(scr.type);
                out->x5 = static_cast<uint64_t>(scr.order);
                out->x6 = regs->x22 + 0x30; // Dart false
                g_hs.phase = kPhaseAddScreenCommit;
                return;
            }
            g_hs.phase = kPhaseReorderAfterAdd;
            continue;
        }
        case kPhaseAddScreenCommit: {
            const uint64_t new_scr = regs->x0;
            g_hs.add_idx++;
            if (is_bad(new_scr)) {
                g_hs.phase = kPhaseAddScreens;
                continue;
            }
            g_hs.added_any = true;
            out->action = kHsCallDart;
            out->target = g_ws_add_screen_addr;
            out->x1 = ws;
            out->x2 = new_scr;
            g_hs.phase = kPhaseAddScreens;
            return;
        }
        case kPhaseReorderAfterAdd: {
            g_hs.phase = kPhaseMutateAndQueueMoves;
            if (g_hs.added_any && g_hs.obsolete_screen_ids.empty()) {
                out->action = kHsCallDart;
                out->target = g_ws_reorder_screens_addr;
                out->x1 = ws;
                return;
            }
            continue;
        }
        case kPhaseMutateAndQueueMoves: {
            std::unordered_map<int64_t, KpadSwapScreen> scr_map;
            for (int i = 0; i < plan->screen_count; ++i) scr_map[plan->screens[i].id] = plan->screens[i];
            std::unordered_map<int64_t, KpadSwapItem> item_map;
            for (int i = 0; i < plan->item_count; ++i) item_map[plan->items[i].id] = plan->items[i];

            std::vector<ScreenView> svs;
            if (!read_screens(ws, &svs)) {
                g_hs.reset();
                return;
            }
            for (const auto &sv : svs) {
                auto sit = scr_map.find(sv.screen_id);
                if (sit != scr_map.end()) {
                    w64(sv.screen_obj, 0x0f, sit->second.order);
                }
                for (int32_t j = 0; j < sv.items_len; ++j) {
                    const uint64_t ci = rptr(sv.items_data, 0x0f + j * 4);
                    if (is_bad(ci)) continue;
                    const uint64_t im = rptr(ci, 0x07);
                    if (is_bad(im)) continue;
                    const int64_t id = r64(im, 0x07);
                    auto iit = item_map.find(id);
                    if (iit == item_map.end()) continue;
                    const auto &t = iit->second;
                    w64(im, 0x2f, t.screen_id);
                    w64(im, 0x37, t.cell_x);
                    w64(im, 0x3f, t.cell_y);
                    w64(im, 0x1f, t.span_x);
                    w64(im, 0x27, t.span_y);
                    if (sv.screen_id != t.screen_id) {
                        g_hs.move_queue.push_back({id, t.screen_id});
                    }
                }
            }
            g_hs.phase = kPhaseCopyMoves;
            continue;
        }
        case kPhaseCopyMoves: {
            std::vector<ScreenView> svs;
            if (!read_screens(ws, &svs)) {
                g_hs.reset();
                return;
            }
            if (g_hs.move_idx < g_hs.move_queue.size()) {
                const auto mv = g_hs.move_queue[g_hs.move_idx++];
                uint64_t found_ci = 0;
                uint64_t dst_rx = 0;
                for (const auto &sv : svs) {
                    if (sv.screen_id == mv.dst_screen_id) dst_rx = sv.items_rx;
                    if (!found_ci) {
                        for (int32_t j = 0; j < sv.items_len; ++j) {
                            const uint64_t ci = rptr(sv.items_data, 0x0f + j * 4);
                            if (is_bad(ci)) continue;
                            const uint64_t im = rptr(ci, 0x07);
                            if (is_bad(im)) continue;
                            if (r64(im, 0x07) == mv.item_id) {
                                found_ci = ci;
                                break;
                            }
                        }
                    }
                }
                if (found_ci && dst_rx) {
                    out->action = kHsCallDart;
                    out->pop_stack_bytes = 16;
                    out->target = g_rxlist_add_addr;
                    out->stack0 = found_ci;
                    out->stack1 = dst_rx;
                    return;
                }
                continue;
            }

            // All cross-screen moves copied; now compact every screen's items list in-place
            // and sort by (cellY, cellX, id), clearing trailing slots to null.
            for (const auto &sv : svs) {
                struct KeptCell {
                    uint32_t ci_w;
                    int64_t y, x, id;
                };
                std::vector<KeptCell> kept;
                std::unordered_set<int64_t> seen_ids;
                for (int32_t j = 0; j < sv.items_len; ++j) {
                    const uint32_t ci_w = r32(sv.items_data, 0x0f + j * 4);
                    const uint64_t ci = decompress(ci_w);
                    if (is_bad(ci)) continue;
                    const uint64_t im = rptr(ci, 0x07);
                    if (is_bad(im)) continue;
                    if (r64(im, 0x2f) != sv.screen_id) continue;
                    const int64_t id = r64(im, 0x07);
                    if (!seen_ids.insert(id).second) continue;
                    kept.push_back({ci_w, r64(im, 0x3f), r64(im, 0x37), id});
                }
                std::sort(kept.begin(), kept.end(), [](const KeptCell &a, const KeptCell &b) {
                    if (a.y != b.y) return a.y < b.y;
                    if (a.x != b.x) return a.x < b.x;
                    return a.id < b.id;
                });
                const int32_t new_len = static_cast<int32_t>(kept.size());
                for (int32_t j = 0; j < new_len; ++j) {
                    *reinterpret_cast<uint32_t *>(sv.items_data + 0x0f + j * 4) = kept[j].ci_w;
                }
                for (int32_t j = new_len; j < sv.items_len; ++j) {
                    *reinterpret_cast<uint32_t *>(sv.items_data + 0x0f + j * 4) = null_w;
                }
                *reinterpret_cast<uint32_t *>(sv.items_list + 0x0b) =
                    static_cast<uint32_t>(new_len << 1);
                g_hs.refresh_screen_ids.push_back(sv.screen_id);
            }
            g_hs.phase = kPhaseRefreshRx;
            continue;
        }
        case kPhaseRefreshRx: {
            if (g_hs.refresh_idx < g_hs.refresh_screen_ids.size()) {
                const int64_t sid = g_hs.refresh_screen_ids[g_hs.refresh_idx++];
                std::vector<ScreenView> svs;
                if (read_screens(ws, &svs)) {
                    for (const auto &sv : svs) {
                        if (sv.screen_id == sid) {
                            out->action = kHsCallDart;
                            out->target = g_rx_refresh_addr;
                            out->x1 = sv.items_rx;
                            return;
                        }
                    }
                }
                continue;
            }
            g_hs.phase = kPhaseUpdateOccupied;
            continue;
        }
        case kPhaseUpdateOccupied: {
            if (g_hs.occupied_idx < g_hs.refresh_screen_ids.size()) {
                const int64_t sid = g_hs.refresh_screen_ids[g_hs.occupied_idx++];
                std::vector<ScreenView> svs;
                if (read_screens(ws, &svs)) {
                    for (const auto &sv : svs) {
                        if (sv.screen_id == sid) {
                            out->action = kHsCallDart;
                            out->target = g_cell_update_occupied_addr;
                            out->x1 = sv.cell_ctrl;
                            out->x2 = sv.items_list;
                            out->x4 = *reinterpret_cast<const uint64_t *>(regs->x27 + 0x70);
                            return;
                        }
                    }
                }
                continue;
            }
            g_hs.phase = kPhaseRebuildRegion1;
            continue;
        }
        case kPhaseRebuildRegion1: {
            g_hs.phase = kPhaseRemoveScreens;
            out->action = kHsCallDart;
            out->target = g_proc_rebuild_region_addr;
            out->x1 = proc;
            return;
        }
        case kPhaseRemoveScreens: {
            if (g_hs.remove_idx < g_hs.obsolete_screen_ids.size()) {
                const int64_t obs_sid = g_hs.obsolete_screen_ids[g_hs.remove_idx++];
                out->action = kHsCallDart;
                out->target = g_ws_bind_screen_removed_addr;
                out->x1 = ws;
                out->x2 = static_cast<uint64_t>(obs_sid);
                return;
            }
            g_hs.phase = g_hs.obsolete_screen_ids.empty() ? kPhaseGetOrientKey : kPhaseFinalRebuildRegion;
            continue;
        }
        case kPhaseFinalRebuildRegion: {
            g_hs.phase = kPhaseGetOrientKey;
            out->action = kHsCallDart;
            out->target = g_proc_rebuild_region_addr;
            out->x1 = proc;
            return;
        }
        case kPhaseGetOrientKey: {
            const uint64_t grid_ctrl = get_static(g_static_grid_ctrl_off);
            if (g_get_db_orient_key_addr && g_save_db_orient_addr && !is_bad(grid_ctrl)) {
                g_hs.phase = kPhaseSaveOrientPref;
                out->action = kHsCallDart;
                out->target = g_get_db_orient_key_addr;
                out->x1 = grid_ctrl;
                return;
            }
            g_hs.phase = kPhaseDone;
            continue;
        }
        case kPhaseSaveOrientPref: {
            const uint64_t pre_key = regs->x0;
            const uint64_t grid_ctrl = get_static(g_static_grid_ctrl_off);
            g_hs.phase = kPhaseDone;
            if (!is_bad(pre_key) && !is_bad(grid_ctrl) && g_save_db_orient_addr) {
                out->action = kHsCallDart;
                out->target = g_save_db_orient_addr;
                out->x1 = grid_ctrl;
                out->x2 = pre_key;
                out->x3 = (plan->new_cols == 6) ? 6ULL : 4ULL;
                logf("split: synced db orient pref (cols=%lld)",
                     static_cast<long long>(plan->new_cols));
                return;
            }
            const uint64_t state_mgr = get_static(g_static_state_mgr_off);
            if (!is_bad(state_mgr)) {
                const uint64_t mode_rx = rptr(state_mgr, 0x6f);
                const uint64_t mode_obj = is_bad(mode_rx) ? 0 : rptr(mode_rx, 0x13);
                if (!is_bad(mode_obj)) {
                    kpad_split_sync_pref_xml(r64(mode_obj, 0x07), plan->new_cols != 6);
                }
            }
            continue;
        }
        case kPhaseDone: {
            struct timespec t1{};
            clock_gettime(CLOCK_MONOTONIC, &t1);
            const int64_t total_us =
                (static_cast<int64_t>(t1.tv_sec) - g_hs.t0.tv_sec) * 1000000LL +
                (t1.tv_nsec - g_hs.t0.tv_nsec) / 1000LL;
            kpad_split_mark_hotswap_done(total_us);
            g_hs.reset();
            out->action = kHsReturnNormal;
            return;
        }
        default:
            g_hs.reset();
            return;
        }
    }
}

__attribute__((visibility("default"), unused)) struct ZygiskNextModule zn_module = {
    ZYGISK_NEXT_API_VERSION,
    on_module_loaded,
};
