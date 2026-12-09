#pragma once
#include <cstddef>
#include <cstdint>

struct LabelSite {
    uint32_t wt_va;  // VA of `add xR, x27, ...; ldr xR, ...` for FontWeight (0 if none)
    uint8_t wt_reg;  // Destination register 0..30
    uint32_t ff_va;  // VA of `add xR, x27, ...; ldr xR, ...` for fontFamily (0 if none)
    uint8_t ff_reg;  // Destination register 0..30
};

struct ResolvedProfile {
    uint32_t build_children_va;
    uint32_t indspace_va;
    uint32_t pad_rows_va;
    uint32_t pad_port_cols_va;
    uint32_t phone_cols_va;
    uint32_t orient_reflow_va;
    uint32_t snap_va;
    uint32_t dock_grid_cfg_va;
    uint32_t toppad_va;
    uint32_t labelsz_h_va;
    uint32_t labelsz_c_va;
    uint32_t check_orient_epilogue_va;
    uint32_t on_mode_change_va;
    uint32_t load_data_va;
    uint32_t static_model_mgr_off;
    uint32_t static_state_mgr_off;
    uint32_t static_grid_ctrl_off;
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

    // Indicator & Dock alignment targets (v1.6.0)
    uint32_t hidearrow_va;
    uint32_t dock_radius_va;
    uint32_t screen_mb_va;
    uint32_t dot_size_va[2];

    // Orientation DB preference sync targets (GridController)
    uint32_t get_db_orient_key_va;
    uint32_t save_db_orient_va;

    // Static FontWeight & MiSans fontFamily pool offsets (from x27)
    uint32_t w500_pool_off;
    uint32_t w600_pool_off;
    uint32_t w700_pool_off;
    uint32_t misans_pool_off;

    // Dynamic label TextStyle sites + stock pool offsets (from x27)
    uint32_t stock_wt_pool_off;
    uint32_t stock_ff_pool_off;
    int32_t label_site_count;
    LabelSite label_sites[24];

    // libapp_launcher.so targets
    uint32_t launcher_check_db_orient_va;
    uint32_t launcher_check_db_orient_call_va;
};

// Scans an executable segment of libapp.so (starting at text_base_va) and fills `out`.
// Returns true if minimum required layout anchors (build_children_va, toppad_va, snap_va)
// were uniquely resolved. Optional sub-features remain 0 if not found.
bool scan_libapp_profile(const uint8_t *text_buf, size_t text_size, uint32_t text_base_va,
                         ResolvedProfile *out);

// Scans an executable segment of libapp_launcher.so for check_db_orient and its callsite.
bool scan_libapp_launcher_orient(const uint8_t *text_buf, size_t text_size,
                                 uint32_t text_base_va, uint32_t *out_fn_va,
                                 uint32_t *out_call_va);
