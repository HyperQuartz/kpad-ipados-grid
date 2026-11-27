// HyperOS 4 (Flutter/Rust) launcher layout & typography module for REDMI K Pad 2.
// Loaded via Zygisk Next + HyperOS Runtime API v1 inside com.miui.home.
//
// Applies:
//   - Landscape 6x5 (cellw 135, cellpad 119.27, cellh 98.5, iconsize 60.7,
//     icontop 18.9, toppad +10.8, dockicon 58.0, indspace 3.0 dp)
//   - Portrait 4x6 aligned to iPad mini 7 (cellw 123.3, cellpad 81.07,
//     cellh 129.5, iconsize 56.0, icontop 36.75, toppad 76.5, pdockicon 56.0 dp)
//   - Icon size: home app icons are sized by the snapshot ShortcutConfigManager
//     takes in initConfig (launcherIconWidth/Height), the icon decoder reads
//     the live IconConfig.iconSize, so the icon size is spliced at the
//     initConfig read and written to both (6 columns -> landscape iconsize,
//     4 columns -> portrait piconsize), with GridConfig.dockHeightPx synced.
//     Dock icon reads via HotSeatsConstants2._dockGridConfig are decoupled to
//     dockicon / pdockicon. debug.kpad.iconsnap=0 disables snapshot splice.
//   - Label typography (12.0 dp, w600 Semibold, fontFamily=MiSans)
//   - Disables GridOccupancyController.onOrientationChanged DB reflow when rows>=5
//     so 6x5 <-> 4x6 rotation never corrupts launcher_rotatable6x5.db.

#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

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

// ---------------------------------------------------------------------------
// HyperCeiler engine loader (required for folder icon sizing).
// ---------------------------------------------------------------------------
struct HcApiEntries {
    uint32_t version;
    int (*hook_func)(void *, void *, void **);
    int (*unhook_func)(void *);
};
using HcNativeInit = void *(*)(const HcApiEntries *);
using HcOnLibraryLoaded = void (*)(const char *, void *);

ZygiskNextAPI g_api{};
HcOnLibraryLoaded g_engine_on_lib_loaded = nullptr;
bool g_engine_loaded = false;

int hc_hook(void *target, void *replacement, void **backup) {
    if (!g_api.inlineHook) return 1;
    return g_api.inlineHook(target, replacement, backup) == ZN_SUCCESS ? 0 : 1;
}

int hc_unhook(void *target) {
    if (!g_api.inlineUnhook) return 1;
    return g_api.inlineUnhook(target) == ZN_SUCCESS ? 0 : 1;
}

bool find_staged_engine(char *out, size_t out_size) {
    char prop[PROP_VALUE_MAX] = {};
    __system_property_get("debug.kpad.hc.engine_path", prop);

    char file_path[1024] = {};
    if (FILE *fp = fopen("/data/local/tmp/kpad_hc_engine_path", "re")) {
        if (fgets(file_path, sizeof(file_path), fp)) {
            file_path[strcspn(file_path, "\r\n")] = '\0';
        }
        fclose(fp);
    }
    const char *candidates[] = {prop, file_path, KPAD_DEFAULT_ENGINE_PATH};
    for (const char *cand : candidates) {
        if (!cand[0]) continue;
        struct stat st;
        if (stat(cand, &st) == 0 && st.st_size > 1000000) {
            snprintf(out, out_size, "%s", cand);
            return true;
        }
    }

    if (FILE *mf = fopen("/proc/self/maps", "re")) {
        char line[512];
        bool mapped_hit = false;
        while (!mapped_hit && fgets(line, sizeof(line), mf)) {
            char *p = strstr(line, "/data/app/");
            if (!p || !strstr(p, "/com.miui.home-")) continue;
            char *apk = strstr(p, "/base.apk");
            if (!apk) continue;
            const size_t prefix_len = static_cast<size_t>(apk - p);
            char candidate[1024];
            if (prefix_len + 40 < sizeof(candidate)) {
                memcpy(candidate, p, prefix_len);
                snprintf(candidate + prefix_len, sizeof(candidate) - prefix_len,
                         "/lib/arm64/libHyperCeilerNative.so");
                struct stat st;
                if (stat(candidate, &st) == 0 && st.st_size > 1000000) {
                    snprintf(out, out_size, "%s", candidate);
                    mapped_hit = true;
                }
            }
        }
        fclose(mf);
        if (mapped_hit) return true;
    }

    DIR *top = opendir("/data/app");
    if (!top) return false;
    bool found = false;
    struct dirent *e1;
    while (!found && (e1 = readdir(top))) {
        if (e1->d_name[0] == '.') continue;
        char mid[512];
        snprintf(mid, sizeof(mid), "/data/app/%s", e1->d_name);
        DIR *second = opendir(mid);
        if (!second) continue;
        struct dirent *e2;
        while (!found && (e2 = readdir(second))) {
            if (strncmp(e2->d_name, "com.miui.home", 13) != 0) continue;
            char candidate[1024];
            snprintf(candidate, sizeof(candidate), "%s/%s/lib/arm64/libHyperCeilerNative.so",
                     mid, e2->d_name);
            struct stat st;
            if (stat(candidate, &st) == 0 && st.st_size > 1000000) {
                snprintf(out, out_size, "%s", candidate);
                found = true;
            }
        }
        closedir(second);
    }
    closedir(top);
    return found;
}

bool load_hyperceiler() {
    char staged[1024];
    if (!find_staged_engine(staged, sizeof(staged))) staged[0] = '\0';
    const char *paths[] = {
        staged,
        "libHyperCeilerNative.so",
        "/data/local/tmp/libHyperCeilerNative.so",
    };
    void *lib = nullptr;
    for (const char *path : paths) {
        if (!path[0]) continue;
        dlerror();
        lib = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
        if (lib) {
            logf("hyperceiler dlopen ok: %s", path);
            break;
        }
    }
    if (!lib) {
        logf("hyperceiler dlopen failed");
        return false;
    }

    auto init = reinterpret_cast<HcNativeInit>(dlsym(lib, "native_init"));
    if (!init) {
        logf("hyperceiler native_init missing");
        return false;
    }

    if (access("/data/local/tmp/kpad_skip_init", F_OK) == 0 ||
        access("/data/adb/modules/kpad_ipados_grid/skip_init", F_OK) == 0) {
        logf("engine dlopen ok, native_init skipped (skip_init flag)");
        g_engine_loaded = true;
        return true;
    }

    HcApiEntries entries{34, hc_hook, hc_unhook};
    void *callback = init(&entries);
    if (!callback) {
        logf("hyperceiler native_init returned null");
        return false;
    }
    g_engine_on_lib_loaded = reinterpret_cast<HcOnLibraryLoaded>(callback);
    g_engine_loaded = true;
    return true;
}

void notify_engine_libapp_loaded() {
    if (!g_engine_on_lib_loaded) return;
    g_engine_on_lib_loaded("libapp.so", nullptr);
}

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

// Landscape 6x5 geometry
__attribute__((visibility("hidden"))) int g_cfg_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_cfg_bits = 0;
__attribute__((visibility("hidden"))) uint64_t g_cfg_pad_bits = 0;
__attribute__((visibility("hidden"))) int g_cfg_pad_en = 0;
__attribute__((visibility("hidden"))) int g_rows_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_rows_val = 5;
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

__attribute__((visibility("hidden"))) int g_dockicon_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_dockicon_bits = 0;
__attribute__((visibility("hidden"))) int g_p_dockicon_en = 0;
__attribute__((visibility("hidden"))) uint64_t g_p_dockicon_bits = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockicon_sites = 0;
__attribute__((visibility("hidden"))) unsigned long long g_dockicon_hits = 0;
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

__attribute__((visibility("hidden"))) void hc_build_children_entry();
__attribute__((visibility("hidden"))) void hc_snap_entry();
__attribute__((visibility("hidden"))) void hc_dock_d0_entry();
__attribute__((visibility("hidden"))) void hc_dock_d1_entry();
__attribute__((visibility("hidden"))) void hc_toppad_entry();
__attribute__((visibility("hidden"))) void hc_labelsz_h_entry();
__attribute__((visibility("hidden"))) void hc_labelsz_c_entry();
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
    "  b 99f\n"

    // --- Landscape (6 columns) ---
    "60:\n"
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
    "  cbz w9, 2f\n"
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

    // --- Portrait (4 columns) ---
    "70:\n"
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
    "  b 81f\n"
    "82:\n"
    "  adrp x9, g_dockh_en\n"
    "  add x9, x9, :lo12:g_dockh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 81f\n"
    "  adrp x9, g_dockh_bits\n"
    "  add x9, x9, :lo12:g_dockh_bits\n"
    "  ldr d2, [x9]\n"
    "  stur d2, [x0, #0x4b]\n"
    "  b 81f\n"
    "83:\n"
    "  adrp x9, g_p_dockh_en\n"
    "  add x9, x9, :lo12:g_p_dockh_en\n"
    "  ldr w9, [x9]\n"
    "  cbz w9, 81f\n"
    "  adrp x9, g_p_dockh_bits\n"
    "  add x9, x9, :lo12:g_p_dockh_bits\n"
    "  ldr d2, [x9]\n"
    "  stur d2, [x0, #0x4b]\n"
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
    },
};

const DartProfile *g_active_profile = nullptr;
uintptr_t g_hooks_base = 0;
size_t g_max_exec_va = 0;

int g_indspace_en = 0;
uint64_t g_indspace_bits = 0;
unsigned long long g_indspace_patches = 0;

int g_labelwt_weight = 600;
unsigned long long g_labelwt_patches = 0;
unsigned long long g_labelff_patches = 0;

int g_orient_noreflow_en = 0;
unsigned long long g_orient_noreflow_patches = 0;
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

bool match_words(const uint32_t *actual, const uint32_t *expected, size_t count) {
    return memcmp(actual, expected, count * sizeof(uint32_t)) == 0;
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
    if (!g_active_profile) return false;
    if (g_toppad_resume) return true;
    uint32_t *site = reinterpret_cast<uint32_t *>(base + g_active_profile->toppad_va);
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
    if (!g_active_profile) return false;
    if (g_snap_resume) return true;
    const uint32_t va = g_active_profile->snap_va;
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
    if (!g_active_profile) return false;
    return patch_return_splice(base, g_active_profile->labelsz_h_va, kLabelszHWords,
                               reinterpret_cast<void *>(hc_labelsz_h_entry), "labelsz_h") &&
           patch_return_splice(base, g_active_profile->labelsz_c_va, kLabelszCWords,
                               reinterpret_cast<void *>(hc_labelsz_c_entry), "labelsz_c");
}

bool install_labelwt_patches(uintptr_t base) {
    if (!g_active_profile || g_labelwt_weight <= 0) return false;
    const bool use_w500 = (g_labelwt_weight == 500);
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
    if (!g_active_profile) return false;
    uint32_t *p = reinterpret_cast<uint32_t *>(base + g_active_profile->orient_reflow_va);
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
    logf("orient_noreflow: patched %#x (%#x -> %#x)", g_active_profile->orient_reflow_va,
         kOrientReflowWords[0], want);
    return true;
}

void install_rowcol_patches(uintptr_t base) {
    if (!g_rows_en || !g_active_profile) return;
    const bool want_five = g_rows_val >= 5;
    struct Site {
        uint32_t va;
        uint32_t stock;
        uint32_t patched;
        const char *name;
    };
    const Site sites[] = {
        {g_active_profile->pad_rows_va, 0xd2800082u, 0xd28000a2u, "pad rows 4->5"},
        {g_active_profile->phone_cols_va, 0xd2800082u, 0xd28000c2u, "phone cols 4->6"},
    };
    for (const Site &s : sites) {
        uint32_t *p = reinterpret_cast<uint32_t *>(base + s.va);
        const uint32_t want = want_five ? s.patched : s.stock;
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
    if (!g_active_profile || (!g_dockicon_en && !g_p_dockicon_en)) return;
    const uint32_t dgc_va = g_active_profile->dock_grid_cfg_va;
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
    g_dockicon_sites += patched;
    logf("dockicon: patched %zu sites via tramp %#zx", patched, tramp_va);
}

void install_indspace_patch(uintptr_t base) {
    if (!g_indspace_en || !g_active_profile) return;
    static const struct {
        double dp;
        uint32_t word;
    } kOpt[] = {
        {2.0, 0x1e601000u}, {3.0, 0x1e611000u}, {4.0, 0x1e621000u}, {5.0, 0x1e629000u},
        {6.0, 0x1e631000u}, {8.0, 0x1e641000u}, {10.0, 0x1e649000u},
        {12.0, 0x1e651000u}, {14.0, 0x1e659000u}, {16.0, 0x1e661000u},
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
    uint32_t *p = reinterpret_cast<uint32_t *>(base + g_active_profile->indspace_va);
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
        double cw = read_prop_double("debug.kpad.cellw", 135.0);
        if (cw <= 0) cw = 135.0;
        memcpy(&g_cfg_bits, &cw, sizeof(cw));
        g_cfg_en = 1;

        double pd = read_prop_double("debug.kpad.cellpad", 119.27);
        if (pd <= 0) pd = 119.27;
        memcpy(&g_cfg_pad_bits, &pd, sizeof(pd));
        g_cfg_pad_en = 1;
        logf("dart cfg cellw=%.2f cellpad=%.2f dp", cw, pd);
    }

    double shift_dp = read_prop_double("debug.kpad.cellshift", 10.8);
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

    g_orient_noreflow_en = (g_rows_val >= 5) ? 1 : 0;
    char rrf[PROP_VALUE_MAX] = {};
    if (__system_property_get("debug.kpad.rotreflow", rrf) > 0) {
        if (rrf[0] == '1') g_orient_noreflow_en = 0;
        else if (rrf[0] == '0') g_orient_noreflow_en = 1;
    }

    double ch = read_prop_double("debug.kpad.cellh", 98.5);
    if (ch <= 0) ch = 98.5;
    memcpy(&g_cellh_bits, &ch, sizeof(ch));
    g_cellh_en = 1;
    logf("dart grid rows=%ld cellh=%.2f dp orient_noreflow=%d", rows_val, ch, g_orient_noreflow_en);

    double isz = read_prop_double("debug.kpad.iconsize", 60.7);
    if (isz < 0) {
        g_icon_en = 0;
    } else {
        if (isz == 0) isz = 60.7;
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

    double di = read_prop_double("debug.kpad.dockicon", 58.0);
    if (di < 0) {
        g_dockicon_en = 0;
    } else {
        if (di == 0) di = 58.0;
        memcpy(&g_dockicon_bits, &di, sizeof(di));
        g_dockicon_en = 1;
    }
    double dh = (g_dockicon_en ? di : isz) * 1.35;
    if (g_dockicon_en || g_icon_en) {
        memcpy(&g_dockh_bits, &dh, sizeof(dh));
        g_dockh_en = 1;
    }
    logf("dart icon=%.2f icontop=%.2f dockicon=%.2f(h=%.2f) dp", isz, itp, di, dh);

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

    // Portrait 4x6 geometry aligned to iPad mini 7.
    double pw = read_prop_double("debug.kpad.pcellw", 123.3);
    if (pw > 0) {
        memcpy(&g_p_cellw_bits, &pw, sizeof(pw));
        g_p_cellw_en = 1;
    }
    double ph = read_prop_double("debug.kpad.pcellh", 129.5);
    if (ph > 0) {
        memcpy(&g_p_cellh_bits, &ph, sizeof(ph));
        g_p_cellh_en = 1;
    }
    double pi = read_prop_double("debug.kpad.piconsize", 56.0);
    if (pi > 0) {
        memcpy(&g_p_icon_bits, &pi, sizeof(pi));
        g_p_icon_en = 1;
    }
    double pit = read_prop_double("debug.kpad.picontop", (ph - pi) * 0.5);
    if (pit > 0) {
        memcpy(&g_p_icontop_bits, &pit, sizeof(pit));
        g_p_icontop_en = 1;
    }
    double plp = read_prop_double("debug.kpad.pcellpad", 81.07);
    if (plp > 0) {
        memcpy(&g_p_pad_bits, &plp, sizeof(plp));
        g_p_pad_en = 1;
    }
    double ptp = read_prop_double("debug.kpad.ptoppad", 76.5);
    if (ptp > 0) {
        memcpy(&g_p_toppad_bits, &ptp, sizeof(ptp));
        g_p_toppad_en = 1;
    }
    double pdi = read_prop_double("debug.kpad.pdockicon", 56.0);
    if (pdi < 0) {
        g_p_dockicon_en = 0;
    } else {
        if (pdi == 0) pdi = 56.0;
        memcpy(&g_p_dockicon_bits, &pdi, sizeof(pdi));
        g_p_dockicon_en = 1;
    }
    double pdh = (g_p_dockicon_en ? pdi : pi) * 1.35;
    if (g_p_dockicon_en || g_p_icon_en) {
        memcpy(&g_p_dockh_bits, &pdh, sizeof(pdh));
        g_p_dockh_en = 1;
    }
    logf("dart portrait: cellw=%.2f cellh=%.2f icon=%.2f icontop=%.2f leftpad=%.2f toppad=%.2f pdock=%.2f(h=%.2f)",
         pw, ph, pi, pit, plp, ptp, pdi, pdh);

    double indv = read_prop_double("debug.kpad.indspace", 3.0);
    if (indv > 0) {
        memcpy(&g_indspace_bits, &indv, sizeof(indv));
        g_indspace_en = 1;
    }

    double lsz = read_prop_double("debug.kpad.labelsize", 12.0);
    if (lsz < 0) {
        g_labelsz_en = 0;
    } else {
        if (lsz == 0) lsz = 12.0;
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

void install_dart_census() {
    static int census_busy = 0;
    CensusGuard guard(&census_busy);
    if (!guard.ok()) return;
    if (__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE)) return;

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
    if (base_count == 0 || !matched) {
        logf("dart census: no image matched known profile");
        return;
    }

    g_active_profile = matched;
    logf("dart census: matched profile %s base=%p", g_active_profile->name,
         reinterpret_cast<void *>(bases[0]));
    init_config_from_props();

    if (!g_dart_island_next) {
        void *anon = mmap(nullptr, 64 * 1024, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (anon == MAP_FAILED) {
            logf("dart island: mmap failed errno=%d", errno);
            return;
        }
        g_dart_island_next = reinterpret_cast<uintptr_t>(anon);
        g_dart_island_end = g_dart_island_next + 64 * 1024;
    }

    for (int b = 0; b < base_count; ++b) {
        if (g_snap_en && (g_icon_en || g_p_icon_en)) install_snap_splice(bases[b]);
        if (g_toppad_en || g_p_toppad_en) install_toppad_splice(bases[b]);
        if (g_labelsz_en) install_labelsz_splices(bases[b]);
        if (g_labelwt_weight > 0) install_labelwt_patches(bases[b]);
        if (g_orient_noreflow_en) install_orient_noreflow_patch(bases[b]);
        install_indspace_patch(bases[b]);
        install_rowcol_patches(bases[b]);
        install_dockicon_patches(bases[b], min_vas[b], max_vas[b]);

        if (g_cfg_en) {
            void *target = reinterpret_cast<void *>(bases[b] + g_active_profile->build_children_va);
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

    __atomic_store_n(&g_hooks_base, bases[0], __ATOMIC_RELEASE);
}

void startup_worker() {
    for (int i = 0; i < 400 && !__atomic_load_n(&g_hooks_base, __ATOMIC_ACQUIRE); ++i) {
        usleep(5000);
    }
    if (g_engine_loaded) {
        notify_engine_libapp_loaded();
    } else {
        load_hyperceiler();
    }
    usleep(2000000);
    logf("ready profile=%s land=%llu top=%.2f(%llu/%llu) port=%llu ptop=%.2f(%llu) "
         "labelsz=%.2f(%llu/%llu) labelwt=%llu/%llu ind=%llu rowcol=%llu orient=%llu "
         "snap=%llu/%llu(%.2f) dock=%llu/%llu",
         g_active_profile ? g_active_profile->name : "none",
         g_cfg_patches, g_toppad_last, g_toppad_hits, g_toppad_applied,
         g_p_patches, g_p_toppad_last, g_p_toppad_applied,
         g_labelsz_last, g_labelsz_hits, g_labelsz_applied,
         g_labelwt_patches, g_labelff_patches,
         g_indspace_patches, g_rowcol_patches, g_orient_noreflow_patches,
         g_snap_applied, g_snap_hits, g_snap_last,
         g_dockicon_sites, g_dockicon_hits);
}

void on_app_specialized(const ZnHyosAppSpecializeArgs *args) {
    if (!args || !args->package_name || strcmp(args->package_name, "com.miui.home") != 0) {
        return;
    }
    open_log_fd();
    flog("specialized pkg=%s pid=%d\n", args->package_name, getpid());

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

    load_hyperceiler();
    flog("engine load finished ok=%d\n", g_engine_loaded ? 1 : 0);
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

} // namespace

__attribute__((visibility("default"), unused)) struct ZygiskNextModule zn_module = {
    ZYGISK_NEXT_API_VERSION,
    on_module_loaded,
};
