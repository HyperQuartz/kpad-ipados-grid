#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/dart_scanner.hpp"

struct Elf64Ehdr {
    uint8_t e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct Elf64Phdr {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};

static bool load_exec_seg(const char *path, std::vector<uint8_t> *out_buf, uint32_t *out_base) {
    FILE *fp = std::fopen(path, "rb");
    if (!fp) {
        std::fprintf(stderr, "open failed: %s\n", path);
        return false;
    }
    Elf64Ehdr eh{};
    if (std::fread(&eh, 1, sizeof(eh), fp) != sizeof(eh)) {
        std::fclose(fp);
        return false;
    }
    std::fseek(fp, static_cast<long>(eh.e_phoff), SEEK_SET);
    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
        Elf64Phdr ph{};
        if (std::fread(&ph, 1, sizeof(ph), fp) != sizeof(ph)) break;
        if (ph.p_type == 1 && (ph.p_flags & 1)) {
            out_buf->resize(static_cast<size_t>(ph.p_filesz));
            std::fseek(fp, static_cast<long>(ph.p_offset), SEEK_SET);
            if (std::fread(out_buf->data(), 1, ph.p_filesz, fp) != ph.p_filesz) {
                std::fclose(fp);
                return false;
            }
            *out_base = static_cast<uint32_t>(ph.p_vaddr);
            std::fclose(fp);
            return true;
        }
    }
    std::fclose(fp);
    return false;
}

static int g_failures = 0;
#define EXPECT_EQ(name, got, want)                                                          \
    do {                                                                                    \
        if (static_cast<uint32_t>(got) != static_cast<uint32_t>(want)) {                    \
            std::printf("  FAIL %-28s got=%#x want=%#x\n", name,                            \
                        static_cast<uint32_t>(got), static_cast<uint32_t>(want));           \
            ++g_failures;                                                                   \
        } else {                                                                            \
            std::printf("  OK   %-28s = %#x\n", name, static_cast<uint32_t>(got));          \
        }                                                                                   \
    } while (0)

int main(int argc, char **argv) {
    const std::string dir = (argc > 1 && argv[1][0]) ? std::string(argv[1]) : "";
    auto resolve_path = [&](const char *rel_name, const char *fallback_abs) -> std::string {
        if (!dir.empty()) return dir + "/" + rel_name;
        return fallback_abs;
    };

    struct Target {
        const char *name;
        std::string path;
        uint32_t build_children, indspace, pad_rows, phone_cols, orient_reflow, snap,
            dock_grid_cfg, toppad, labelsz_h, labelsz_c, dock_iconh, calc_hmargin, calc_minh;
        uint32_t check_orient_epi, on_mode_change, load_data, static_model_mgr, static_state_mgr,
            static_grid_ctrl, static_ws_ctrl, static_model_proc;
        uint32_t ws_gen, ws_add, ws_reord, ws_bind, rx_add, rx_ref, cell_occ, proc_reb;
        uint32_t get_key, save_db, w500_off, w600_off, misans_off;
        int32_t label_sites;
        uint32_t hidearrow, dock_radius, screen_mb, dot0, dot1;
    };

    const Target targets[] = {
        {
            "8.01.02.8604",
            resolve_path("8604_libapp.so", "d:/Harness/kpad-ipados-grid/build/apk/libapp.so"),
            0x14df160u, 0x14eca74u, 0x1b999ccu, 0x1b9b0d4u, 0x918194u, 0xd0f4d0u,
            0x9e32dcu, 0x14106d8u, 0xa8ca18u, 0xa9836cu, 0x9e6df8u, 0u, 0x9e6b88u,
            0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
            0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
            0u, 0u, 0x23708u, 0x23710u, 0x7fb58u, 13,
            0x113290cu, 0x9e6bdcu, 0x8f1824u, 0x112ef14u, 0x112f340u,
        },
        {
            "8.01.03.308",
            resolve_path("308_libapp.so", "d:/Harness/kpad-ipados-grid/build/iconscale/re/libapp.dis.so"),
            0x15d17a0u, 0x15df7d4u, 0x1cabd34u, 0x1cad43cu, 0xa7bb2cu, 0xdd19f4u,
            0x9da2ecu, 0x14f7990u, 0xaebf60u, 0xaf9b5cu, 0xa88fa0u, 0xa88c9cu, 0xa88d30u,
            0xa7b38cu, 0x1a0e3dcu, 0x1a0ebb4u, 0x2680u, 0x2688u, 0x2898u, 0x2a98u, 0x3490u,
            0x94a200u, 0x949834u, 0x953644u, 0x947f1cu, 0xba90d0u, 0x8d89fcu, 0x9dc52cu, 0xad4c64u,
            0xa7c010u, 0x1a72124u, 0x192c8u, 0x192d0u, 0x84618u, 13,
            0x1091630u, 0xa88d84u, 0x919dd4u, 0x1255b84u, 0x1255fa8u,
        },
        {
            "8.01.03.311",
            resolve_path("311_libapp.so", "d:/Harness/kpad-ipados-grid/re/home/libs/lib/arm64-v8a/libapp.so"),
            0x15d0180u, 0x15de1b4u, 0x1caa26cu, 0x1cab974u, 0xa7bad0u, 0xdd13d0u,
            0x9da2dcu, 0x14f6e0cu, 0xaebee8u, 0xaf9ae4u, 0xa88f44u, 0xa88c40u, 0xa88cd4u,
            0xa7b330u, 0x1a0cdc0u, 0x1a0d598u, 0x2680u, 0x2688u, 0x2898u, 0x2a98u, 0x3490u,
            0x94a1f8u, 0x94982cu, 0x953638u, 0x947f14u, 0xba8c08u, 0x8d89fcu, 0x9dc51cu, 0xad4becu,
            0xa7bfb4u, 0x1a70b0cu, 0x192c8u, 0x192d0u, 0x84568u, 13,
            0x1090510u, 0xa88d28u, 0x919dccu, 0x1254b00u, 0x1254f24u,
        },
    };

    for (const auto &t : targets) {
        std::printf("=== Testing %s ===\n", t.name);
        std::vector<uint8_t> buf;
        uint32_t base = 0;
        if (!load_exec_seg(t.path.c_str(), &buf, &base)) {
            ++g_failures;
            continue;
        }
        ResolvedProfile rp{};
        bool ok = scan_libapp_profile(buf.data(), buf.size(), base, &rp);
        EXPECT_EQ("scan_ok", ok ? 1 : 0, 1);
        EXPECT_EQ("build_children_va", rp.build_children_va, t.build_children);
        EXPECT_EQ("indspace_va", rp.indspace_va, t.indspace);
        EXPECT_EQ("pad_rows_va", rp.pad_rows_va, t.pad_rows);
        EXPECT_EQ("pad_port_cols_va", rp.pad_port_cols_va, t.pad_rows - 0x08u);
        EXPECT_EQ("phone_cols_va", rp.phone_cols_va, t.phone_cols);
        EXPECT_EQ("orient_reflow_va", rp.orient_reflow_va, t.orient_reflow);
        EXPECT_EQ("snap_va", rp.snap_va, t.snap);
        EXPECT_EQ("dock_grid_cfg_va", rp.dock_grid_cfg_va, t.dock_grid_cfg);
        EXPECT_EQ("toppad_va", rp.toppad_va, t.toppad);
        EXPECT_EQ("labelsz_h_va", rp.labelsz_h_va, t.labelsz_h);
        EXPECT_EQ("labelsz_c_va", rp.labelsz_c_va, t.labelsz_c);
        EXPECT_EQ("dock_iconh_va", rp.dock_iconh_va, t.dock_iconh);
        if (t.calc_hmargin) EXPECT_EQ("calc_hmargin_va", rp.calc_hmargin_va, t.calc_hmargin);
        EXPECT_EQ("calc_minh_va", rp.calc_minh_va, t.calc_minh);
        EXPECT_EQ("w500_pool_off", rp.w500_pool_off, t.w500_off);
        EXPECT_EQ("w600_pool_off", rp.w600_pool_off, t.w600_off);
        EXPECT_EQ("misans_pool_off", rp.misans_pool_off, t.misans_off);
        EXPECT_EQ("label_site_count", rp.label_site_count, t.label_sites);
        EXPECT_EQ("hidearrow_va", rp.hidearrow_va, t.hidearrow);
        EXPECT_EQ("dock_radius_va", rp.dock_radius_va, t.dock_radius);
        EXPECT_EQ("screen_mb_va", rp.screen_mb_va, t.screen_mb);
        EXPECT_EQ("dot_size_va[0]", rp.dot_size_va[0], t.dot0);
        EXPECT_EQ("dot_size_va[1]", rp.dot_size_va[1], t.dot1);
        if (t.on_mode_change) {
            EXPECT_EQ("check_orient_epi", rp.check_orient_epilogue_va, t.check_orient_epi);
            EXPECT_EQ("on_mode_change_va", rp.on_mode_change_va, t.on_mode_change);
            EXPECT_EQ("load_data_va", rp.load_data_va, t.load_data);
            EXPECT_EQ("static_model_mgr_off", rp.static_model_mgr_off, t.static_model_mgr);
            EXPECT_EQ("static_state_mgr_off", rp.static_state_mgr_off, t.static_state_mgr);
            EXPECT_EQ("static_grid_ctrl_off", rp.static_grid_ctrl_off, t.static_grid_ctrl);
            EXPECT_EQ("static_ws_ctrl_off", rp.static_ws_ctrl_off, t.static_ws_ctrl);
            EXPECT_EQ("static_model_proc_off", rp.static_model_proc_off, t.static_model_proc);
            EXPECT_EQ("ws_gen_empty_screen_va", rp.ws_gen_empty_screen_va, t.ws_gen);
            EXPECT_EQ("ws_add_screen_va", rp.ws_add_screen_va, t.ws_add);
            EXPECT_EQ("ws_reorder_screens_va", rp.ws_reorder_screens_va, t.ws_reord);
            EXPECT_EQ("ws_bind_screen_removed_va", rp.ws_bind_screen_removed_va, t.ws_bind);
            EXPECT_EQ("rxlist_add_va", rp.rxlist_add_va, t.rx_add);
            EXPECT_EQ("rx_refresh_va", rp.rx_refresh_va, t.rx_ref);
            EXPECT_EQ("cell_update_occupied_va", rp.cell_update_occupied_va, t.cell_occ);
            EXPECT_EQ("proc_rebuild_region_va", rp.proc_rebuild_region_va, t.proc_reb);
            EXPECT_EQ("get_db_orient_key_va", rp.get_db_orient_key_va, t.get_key);
            EXPECT_EQ("save_db_orient_va", rp.save_db_orient_va, t.save_db);
        }
        std::printf("  INFO stock_wt=%#x stock_ff=%#x\n",
                    rp.stock_wt_pool_off, rp.stock_ff_pool_off);
    }

    std::printf("=== Testing 8.01.03.311 libapp_launcher.so ===\n");
    std::vector<uint8_t> lbuf;
    uint32_t lbase = 0;
    const std::string lpath = resolve_path(
        "311_libapp_launcher.so",
        "C:/Users/17603/.gemini/antigravity/brain/448a10ec-1338-460f-86c4-657270d000a3/scratch/311/libapp_launcher.so");
    if (load_exec_seg(lpath.c_str(), &lbuf, &lbase)) {
        uint32_t fn_va = 0, call_va = 0;
        bool lok = scan_libapp_launcher_orient(lbuf.data(), lbuf.size(), lbase, &fn_va, &call_va);
        EXPECT_EQ("launcher_scan_ok", lok ? 1 : 0, 1);
        EXPECT_EQ("launcher_check_db_orient_va", fn_va, 0x9699f0u);
        EXPECT_EQ("launcher_check_db_orient_call_va", call_va, 0x7ebc08u);
    } else {
        ++g_failures;
    }

    std::printf("\nTotal failures: %d\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
