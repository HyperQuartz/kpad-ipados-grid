#pragma once
#include <cstdint>

struct KpadSwapScreen {
    int64_t id;
    int64_t order;
    int64_t type;
};

struct KpadSwapItem {
    int64_t id;
    int64_t screen_id;
    int64_t cell_x;
    int64_t cell_y;
    int64_t span_x;
    int64_t span_y;
};

struct KpadSwapPlan {
    int screen_count;
    int item_count;
    int64_t new_cols;
    int64_t swap_us;
    KpadSwapScreen screens[32];
    KpadSwapItem items[512];
};

struct KpadLiveSnapshot {
    int screen_count;
    int item_count;
    KpadSwapScreen screens[32];
    KpadSwapItem items[512];
};

extern "C" int kpad_split_on_orient(int64_t new_cols, int64_t mode_idx,
                                    const KpadLiveSnapshot *live_mem);
extern "C" void kpad_split_pre_load(int64_t new_cols, int64_t mode_idx);
extern "C" const KpadSwapPlan *kpad_split_get_last_plan();
extern "C" void kpad_split_mark_hotswap_done(int64_t total_us);
void kpad_split_set_reset(bool reset);
bool kpad_split_sync_pref_xml(int64_t mode_idx, bool is_vertical);
