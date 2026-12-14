#include "dart_scanner.hpp"

#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kDartPrologue = 0xa9bf79fdu;
constexpr uint32_t kRetInsn = 0xd65f03c0u;

inline uint32_t rd32(const uint8_t *buf, size_t off) {
    uint32_t v;
    std::memcpy(&v, buf + off, sizeof(v));
    return v;
}

inline bool is_bl(uint32_t w, uint32_t va, uint32_t *out_target) {
    if ((w & 0xFC000000u) != 0x94000000u) return false;
    int32_t imm = static_cast<int32_t>(w << 6) >> 6;
    *out_target = static_cast<uint32_t>(static_cast<int64_t>(va) + static_cast<int64_t>(imm) * 4);
    return true;
}

inline bool is_b_or_bl_or_cond_or_cbz(uint32_t w) {
    if ((w & 0x7C000000u) == 0x14000000u) return true; // b / bl
    if ((w & 0xFF000010u) == 0x54000000u) return true; // b.cond
    if ((w & 0x7E000000u) == 0x34000000u) return true; // cbz / cbnz
    if ((w & 0x7E000000u) == 0x36000000u) return true; // tbz / tbnz
    return false;
}

std::vector<uint32_t> find_exact(const uint8_t *buf, size_t size, uint32_t base_va,
                                 const uint32_t *words, size_t nwords) {
    std::vector<uint32_t> hits;
    if (size < nwords * 4) return hits;
    const size_t limit = size - nwords * 4;
    for (size_t off = 0; off <= limit; off += 4) {
        bool ok = true;
        for (size_t i = 0; i < nwords; ++i) {
            if (rd32(buf, off + i * 4) != words[i]) {
                ok = false;
                break;
            }
        }
        if (ok) hits.push_back(base_va + static_cast<uint32_t>(off));
    }
    return hits;
}

struct MaskedWord {
    uint32_t mask; // 0 = wildcard
    uint32_t val;
};

std::vector<uint32_t> find_masked(const uint8_t *buf, size_t size, uint32_t base_va,
                                  const MaskedWord *pat, size_t nwords) {
    std::vector<uint32_t> hits;
    if (size < nwords * 4) return hits;
    const size_t limit = size - nwords * 4;
    for (size_t off = 0; off <= limit; off += 4) {
        bool ok = true;
        for (size_t i = 0; i < nwords; ++i) {
            if (pat[i].mask == 0) continue;
            if ((rd32(buf, off + i * 4) & pat[i].mask) != pat[i].val) {
                ok = false;
                break;
            }
        }
        if (ok) hits.push_back(base_va + static_cast<uint32_t>(off));
    }
    return hits;
}

uint32_t find_unique_exact(const uint8_t *buf, size_t size, uint32_t base_va,
                           const uint32_t *words, size_t nwords) {
    auto hits = find_exact(buf, size, base_va, words, nwords);
    return hits.size() == 1 ? hits[0] : 0;
}

uint32_t backtrack_prologue(const uint8_t *buf, size_t size, uint32_t base_va, uint32_t va,
                            uint32_t max_back = 0x2000) {
    if (va < base_va) return 0;
    size_t off = va - base_va;
    if (off >= size) return 0;
    size_t stop = (off > max_back) ? (off - max_back) : 0;
    for (size_t p = off;; p -= 4) {
        if (rd32(buf, p) == kDartPrologue) return base_va + static_cast<uint32_t>(p);
        if (p <= stop || p < 4) break;
    }
    return 0;
}

std::vector<uint32_t> find_bl_callers(const uint8_t *buf, size_t size, uint32_t base_va,
                                      uint32_t target_va) {
    std::vector<uint32_t> callers;
    if (!target_va) return callers;
    for (size_t off = 0; off + 4 <= size; off += 4) {
        uint32_t t = 0;
        if (is_bl(rd32(buf, off), base_va + static_cast<uint32_t>(off), &t) && t == target_va) {
            callers.push_back(base_va + static_cast<uint32_t>(off));
        }
    }
    return callers;
}

uint32_t norm_prologue_word(uint32_t w) {
    if (is_b_or_bl_or_cond_or_cbz(w)) return 0;
    if ((w & 0xFFC003E0u) == 0x91400360u) return 0; // add xN, x27, #imm, lsl #12
    if ((w & 0xFFC00000u) == 0xf9400000u) {         // ldr xN, [xM, #imm]
        uint32_t rn = (w >> 5) & 31u;
        if (rn == 0 || rn == 1 || rn == 2 || rn == 3 || rn == 4 || rn == 16 || rn == 17 || rn == 27) {
            return w & 0xFFC003FFu;
        }
    }
    if ((w & 0xFFC00000u) == 0xfd400000u) { // ldr dN, [xM, #imm]
        return w & 0xFFC003FFu;
    }
    return w;
}

// Match a 24-word Dart function prologue (generated from 8.01.03.311 reference) with normalized
// branch / pool / static offsets. Requires unique 1 hit across the entire .text segment.
uint32_t find_unique_by_prologue24(const uint8_t *buf, size_t size, uint32_t base_va,
                                   const uint32_t raw24[24]) {
    if (size < 24 * 4) return 0;
    uint32_t npat[24];
    for (int i = 0; i < 24; ++i) npat[i] = norm_prologue_word(raw24[i]);

    uint32_t found = 0;
    const size_t limit = size - 24 * 4;
    for (size_t off = 0; off <= limit; off += 4) {
        if (rd32(buf, off) != kDartPrologue) continue;
        bool ok = true;
        for (int j = 1; j < 24; ++j) {
            if (npat[j] == 0) continue;
            if (norm_prologue_word(rd32(buf, off + static_cast<size_t>(j) * 4)) != npat[j]) {
                ok = false;
                break;
            }
        }
        if (ok) {
            if (found != 0) return 0; // ambiguous
            found = base_va + static_cast<uint32_t>(off);
        }
    }
    return found;
}

uint32_t decode_static_load_pair(const uint8_t *buf, size_t off, size_t max_off) {
    if (off + 8 > max_off) return 0;
    uint32_t w0 = rd32(buf, off);
    if ((w0 & 0xFFFFFFE0u) != 0xf9403f40u) return 0; // ldr xN, [x26, #0x78]
    uint32_t rn = w0 & 31u;
    uint32_t w1 = rd32(buf, off + 4);
    if ((w1 & 0xFFC003E0u) != (0xf9400000u | (rn << 5))) return 0;
    return ((w1 >> 10) & 0xFFFu) << 3;
}

} // namespace

bool scan_libapp_profile(const uint8_t *text_buf, size_t text_size, uint32_t text_base_va,
                         ResolvedProfile *out) {
    if (!text_buf || text_size < 0x10000 || !out) return false;
    std::memset(out, 0, sizeof(*out));

    // 1. Exact 1-hit signatures
    static constexpr uint32_t kToppad[4] = {0xf85f03a4u, 0xb843b082u, 0x8b1c8042u, 0xfc40f040u};
    static constexpr uint32_t kLabelszH[4] = {0xf85e03a2u, 0x93417c50u, 0x1e620203u, 0x1e620860u};
    static constexpr uint32_t kLabelszC[4] = {0x93417c10u, 0x1e620201u, 0x1e600822u, 0x4ea21c40u};
    static constexpr uint32_t kSnap[5] = {0xb846b001u, 0x8b1c8021u, 0xfc417020u, 0xfc1a83a0u,
                                          0xfc42b001u};
    static constexpr uint32_t kCalcMinH[4] = {0xf85f03a0u, 0xfc40f001u, 0xfc5d03a2u, 0x1e620824u};

    out->toppad_va = find_unique_exact(text_buf, text_size, text_base_va, kToppad, 4);
    out->labelsz_h_va = find_unique_exact(text_buf, text_size, text_base_va, kLabelszH, 4);
    out->labelsz_c_va = find_unique_exact(text_buf, text_size, text_base_va, kLabelszC, 4);
    out->snap_va = find_unique_exact(text_buf, text_size, text_base_va, kSnap, 5);
    out->calc_minh_va = find_unique_exact(text_buf, text_size, text_base_va, kCalcMinH, 4);

    // hidearrow: LauncherIndicatorState._getCurrentIndicatorType `mov x0, #2` (0xd2800040) / `#0` (0xd2800000)
    static constexpr MaskedWord kHideArrow[9] = {
        {0xFFFFFFFFu, 0x372000a0u}, {0xFFFFFFBFu, 0xd2800000u}, {0xFFFFFFFFu, 0xaa1d03efu},
        {0xFFFFFFFFu, 0xa8c179fdu}, {0xFFFFFFFFu, 0xd65f03c0u}, {0xFFFFFFFFu, 0xd2800000u},
        {0xFFFFFFFFu, 0xaa1d03efu}, {0xFFFFFFFFu, 0xa8c179fdu}, {0xFFFFFFFFu, 0xd65f03c0u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kHideArrow, 9);
        if (hits.size() == 1) out->hidearrow_va = hits[0] + 0x04u;
    }

    // dock_radius: Dock corner radius baseIconRadius `fmov d1, #16.0` (0x1e661001)
    static constexpr MaskedWord kDockRadius[6] = {
        {0xFFE01FFFu, 0x1e601001u}, {0xFFE0FC00u, 0x1e601800u}, {0xFFE0FC00u, 0x1e600800u},
        {0xFFE0FC00u, 0x1e603800u}, {0xFFE0FC00u, 0x1e601800u}, {0xFFE0FC00u, 0x1e602800u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kDockRadius, 6);
        if (hits.size() == 1) out->dock_radius_va = hits[0];
    }

    // screen_mb: GridController.screenMarginBottom prologue
    static constexpr MaskedWord kScreenMb[10] = {
        {0xFFFFFFFFu, 0xa9bf79fdu}, {0xFFFFFFFFu, 0xaa0f03fdu}, {0xFFFFFFFFu, 0xd10041efu},
        {0xFFFFFFFFu, 0xaa0103e0u}, {0xFC000000u, 0x94000000u}, {0xFFFFFFFFu, 0x372000a0u},
        {0xFFFFFFFFu, 0x6e201c00u}, {0xFFFFFFFFu, 0xaa1d03efu}, {0xFFFFFFFFu, 0xa8c179fdu},
        {0xFFFFFFFFu, 0xd65f03c0u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kScreenMb, 10);
        if (hits.size() == 1) out->screen_mb_va = hits[0];
    }

    // dot_size: _DotsIndicator._buildDotWithOpacity inactive & active Size(dotW, dotH) load sites
    static constexpr MaskedWord kDotSize[6] = {
        {0xFFC003FFu, 0x91400360u}, {0xFFC003FFu, 0xf9400000u}, {0xFFE00FFFu, 0xf80003a1u},
        {0x00000000u, 0x00000000u}, {0xFFE00FFFu, 0xfc0003a0u}, {0x00000000u, 0x00000000u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kDotSize, 6);
        std::vector<uint32_t> valid;
        for (uint32_t va : hits) {
            size_t o = va - text_base_va;
            uint32_t w3 = rd32(text_buf, o + 12);
            uint32_t w5 = rd32(text_buf, o + 20);
            bool ok3 = (w3 == 0xfc407000u) || ((w3 & 0xFFE01FFFu) == 0x1e601000u);
            bool ok5 = (w5 == 0xfc40f001u) || ((w5 & 0xFFE01FFFu) == 0x1e601001u);
            if (ok3 && ok5) valid.push_back(va);
        }
        std::vector<std::pair<uint32_t, uint32_t>> pairs;
        for (size_t i = 0; i < valid.size(); ++i) {
            for (size_t j = i + 1; j < valid.size(); ++j) {
                if (valid[j] - valid[i] < 0x800u) {
                    size_t o1 = valid[i] - text_base_va;
                    size_t o2 = valid[j] - text_base_va;
                    if (rd32(text_buf, o1) == rd32(text_buf, o2) &&
                        rd32(text_buf, o1 + 4) == rd32(text_buf, o2 + 4)) {
                        pairs.push_back({valid[i], valid[j]});
                    }
                }
            }
        }
        if (pairs.size() == 1) {
            out->dot_size_va[0] = pairs[0].first;
            out->dot_size_va[1] = pairs[0].second;
        }
    }

    // orient_reflow: word 0 may be stock (0xb50000a0) or patched (0x14000003)
    static constexpr MaskedWord kOrientReflow[5] = {
        {0u, 0u},
        {0xFFFFFFFFu, 0xf840f020u},
        {0xFFFFFFFFu, 0xb5000060u},
        {0xFFFFFFFFu, 0xaa0103e2u},
        {0xFFFFFFFFu, 0x140000c6u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kOrientReflow, 5);
        std::vector<uint32_t> filtered;
        for (uint32_t va : hits) {
            uint32_t w0 = rd32(text_buf, va - text_base_va);
            if (w0 == 0xb50000a0u || w0 == 0x14000003u) filtered.push_back(va);
        }
        if (filtered.size() == 1) out->orient_reflow_va = filtered[0];
    }

    // 2. Masked 1-hit layout signatures
    // indspace: prologue + mov x0,x1 + bl + ldur d0,[x0,#0x7f] + epilogue -> +0x10
    static constexpr MaskedWord kIndSpace[8] = {
        {0xFFFFFFFFu, 0xa9bf79fdu}, {0xFFFFFFFFu, 0xaa0f03fdu}, {0xFFFFFFFFu, 0xaa0103e0u},
        {0xFC000000u, 0x94000000u}, {0xFFFFFFFFu, 0xfc47f000u}, {0xFFFFFFFFu, 0xaa1d03efu},
        {0xFFFFFFFFu, 0xa8c179fdu}, {0xFFFFFFFFu, 0xd65f03c0u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kIndSpace, 8);
        if (hits.size() == 1) out->indspace_va = hits[0] + 0x10u;
    }

    // pad_rows: mov x2,#6; mov x0,#4/#5; b +0xc; mov x2,#4/#5; mov x0,#6; lsl; stur; lsl; stur
    static constexpr MaskedWord kPadRows[9] = {
        {0xFFFFFFFFu, 0x54000081u}, {0xFFFFFFFFu, 0xd28000c2u}, {0xFFFFFFDFu, 0xd2800080u},
        {0xFFFFFFFFu, 0x14000003u}, {0xFFFFFFDFu, 0xd2800082u}, {0xFFFFFFFFu, 0xd28000c0u},
        {0xFFFFFFFFu, 0xd37ff843u}, {0xFFFFFFFFu, 0xf81e03a3u}, {0xFFFFFFFFu, 0xd37ff802u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kPadRows, 9);
        if (hits.size() == 1) {
            out->pad_port_cols_va = hits[0] + 0x08u;
            out->pad_rows_va = hits[0] + 0x10u;
        }
    }

    // phone_cols: mov x1, x0; mov x2, #4/#6; stur x0,[x29,#-0x10]; bl; mov x1,x0; ldur x0,[x29,#-0x10]; ldur w2,[x0,#0xf]
    static constexpr MaskedWord kPhoneCols[7] = {
        {0xFFFFFFFFu, 0xaa0003e1u}, {0xFFFFFFBFu, 0xd2800082u}, {0xFFFFFFFFu, 0xf81f03a0u},
        {0xFC000000u, 0x94000000u}, {0xFFFFFFFFu, 0xaa0003e1u}, {0xFFFFFFFFu, 0xf85f03a0u},
        {0xFFFFFFFFu, 0xb840f002u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kPhoneCols, 7);
        if (hits.size() == 1) out->phone_cols_va = hits[0] + 0x04u;
    }

    // build_children_va: CellLayout._buildChildren prologue
    static constexpr MaskedWord kBuildChildren[13] = {
        {0xFFFFFFFFu, 0xa9bf79fdu}, {0xFFFFFFFFu, 0xaa0f03fdu},
        {0xFF0003FFu, 0xd10001efu}, // sub x15, x15, #imm
        {0xFFFFFFFFu, 0xf81f83a1u}, {0xFFFFFFFFu, 0xf81f03a2u},
        {0xFFFFFFFFu, 0xf81e83a3u}, {0xFFFFFC1Fu, 0xd2800001u}, // mov x1, #N
        {0xFC000000u, 0x94000000u}, // bl
        {0xFFFFFFFFu, 0xaa0003e3u}, {0xFFFFFFFFu, 0xf85f83a2u},
        {0xFFFFFFFFu, 0xf81c83a3u}, {0xFFFFFFFFu, 0xb800f062u},
        {0xFFFFFFFFu, 0xf85e83a4u},
    };
    {
        auto hits = find_masked(text_buf, text_size, text_base_va, kBuildChildren, 13);
        std::vector<uint32_t> filtered;
        for (uint32_t va : hits) {
            size_t off = va - text_base_va;
            bool has_cw = false, has_ch = false, has_cx = false;
            for (size_t k = 8; k < 220 && off + k * 4 + 4 <= text_size; ++k) {
                uint32_t w = rd32(text_buf, off + k * 4);
                if (w == kRetInsn) break;
                if (w == 0xfc42b060u || (w & 0xFFFFFC00u) == 0xfc42b000u) has_cw = true;
                if ((w & 0xFFFFFC00u) == 0xfc433000u) has_ch = true;
                if ((w & 0xFFFFFC00u) == 0xf841b000u) has_cx = true;
            }
            if (has_cw && has_ch && has_cx) filtered.push_back(va);
        }
        if (filtered.size() == 1) out->build_children_va = filtered[0];
    }

    // dock_grid_cfg_va: kDockGridCfgSig + backtrack -0x58 + >30 callers
    static constexpr uint32_t kDockGridCfgSig[5] = {0xb846b001u, 0x8b1c8021u, 0xfc417020u,
                                                    0x6e211c21u, 0x1e612000u};
    {
        auto hits = find_exact(text_buf, text_size, text_base_va, kDockGridCfgSig, 5);
        uint32_t best_va = 0;
        size_t best_cnt = 0;
        for (uint32_t hit : hits) {
            if (hit < text_base_va + 0x58) continue;
            uint32_t cand = hit - 0x58u;
            if (rd32(text_buf, cand - text_base_va) != kDartPrologue) continue;
            auto callers = find_bl_callers(text_buf, text_size, text_base_va, cand);
            if (callers.size() > best_cnt) {
                best_cnt = callers.size();
                best_va = cand;
            }
        }
        if (best_cnt >= 20) out->dock_grid_cfg_va = best_va;
    }

    // calc_hmargin_va: search backward from calc_minh_va
    if (out->calc_minh_va > text_base_va + 0x120) {
        size_t start_off = (out->calc_minh_va - text_base_va) - 0x120;
        size_t end_off = (out->calc_minh_va - text_base_va);
        for (size_t off = start_off; off + 16 <= end_off; off += 4) {
            uint32_t w0 = rd32(text_buf, off);
            uint32_t w1 = rd32(text_buf, off + 4);
            uint32_t w2 = rd32(text_buf, off + 8);
            uint32_t w3 = rd32(text_buf, off + 12);
            if ((w0 & 0xFFC003FFu) == 0x91400371u && (w1 & 0xFFC003FFu) == 0xfd400222u &&
                w2 == 0x1e623803u && w3 == 0x6e201c00u) {
                out->calc_hmargin_va = text_base_va + static_cast<uint32_t>(off);
                break;
            }
        }
    }

    // dock_iconh_va: caller of dock_grid_cfg_va matching HotSeatsConstants2.iconHeight
    if (out->dock_grid_cfg_va) {
        auto callers = find_bl_callers(text_buf, text_size, text_base_va, out->dock_grid_cfg_va);
        for (uint32_t cva : callers) {
            size_t coff = cva - text_base_va;
            if (coff + 36 > text_size) continue;
            if (rd32(text_buf, coff + 4) == 0xb846b001u &&
                rd32(text_buf, coff + 8) == 0x8b1c8021u &&
                rd32(text_buf, coff + 12) == 0xfc417021u &&
                (rd32(text_buf, coff + 16) & 0xFFC003FFu) == 0x91400371u &&
                (rd32(text_buf, coff + 20) & 0xFFC003FFu) == 0xfd400222u &&
                rd32(text_buf, coff + 24) == 0x1e620820u &&
                rd32(text_buf, coff + 28) == 0xaa1d03efu) {
                out->dock_iconh_va = cva + 16u;
                break;
            }
        }
    }

    // 3. Call-graph resolution from orient_reflow_va -> onOrientationChanged & checkPadDataOrientationWhenLoading
    if (out->orient_reflow_va) {
        uint32_t oc_va = backtrack_prologue(text_buf, text_size, text_base_va,
                                            out->orient_reflow_va, 0x600);
        if (oc_va) {
            // Resolve get_db_orient_key_va inside onOrientationChanged (after orient_reflow_va)
            size_t or_off = out->orient_reflow_va - text_base_va;
            for (size_t off = or_off; off < or_off + 0x400 && off + 4 <= text_size; off += 4) {
                uint32_t w = rd32(text_buf, off);
                if (w == kRetInsn) break;
                uint32_t tgt = 0;
                if (is_bl(w, text_base_va + static_cast<uint32_t>(off), &tgt)) {
                    size_t toff = tgt - text_base_va;
                    if (toff + 0x80 <= text_size && rd32(text_buf, toff) == kDartPrologue) {
                        // getDbDataOrientationPreKey checks 0x7100081f / cmp w2,#2 / #4 / #6
                        bool has_cmp = false;
                        for (size_t k = 0; k < 40 && toff + k * 4 < text_size; ++k) {
                            uint32_t tw = rd32(text_buf, toff + k * 4);
                            if (tw == 0xf100085fu || tw == 0x7100081fu) {
                                has_cmp = true;
                                break;
                            }
                        }
                        if (has_cmp) {
                            out->get_db_orient_key_va = tgt;
                            break;
                        }
                    }
                }
            }

            // static_state_mgr_off: first static load inside getDbDataOrientationPreKey
            if (out->get_db_orient_key_va) {
                size_t gk_off = out->get_db_orient_key_va - text_base_va;
                for (size_t off = gk_off; off < gk_off + 0x80 && off + 8 <= text_size; off += 4) {
                    if (rd32(text_buf, off) == kRetInsn) break;
                    uint32_t soff = decode_static_load_pair(text_buf, off, text_size);
                    if (soff) {
                        out->static_state_mgr_off = soff;
                        break;
                    }
                }
            }

            // Resolve save_db_orient_va from callers of get_db_orient_key_va
            if (out->get_db_orient_key_va) {
                auto key_callers =
                    find_bl_callers(text_buf, text_size, text_base_va, out->get_db_orient_key_va);
                for (uint32_t cva : key_callers) {
                    uint32_t p = backtrack_prologue(text_buf, text_size, text_base_va, cva, 0x200);
                    if (p && p != oc_va) {
                        out->save_db_orient_va = p;
                        break;
                    }
                }
            }

            // Unique caller of onOrientationChanged -> checkPadDataOrientationWhenLoading
            auto oc_callers = find_bl_callers(text_buf, text_size, text_base_va, oc_va);
            if (oc_callers.size() == 1) {
                uint32_t chk_va = backtrack_prologue(text_buf, text_size, text_base_va,
                                                     oc_callers[0], 0x400);
                if (chk_va) {
                    size_t chk_off = chk_va - text_base_va;
                    // Find epilogue (aa1603e0 aa1d03ef a8c179fd d65f03c0)
                    static constexpr uint32_t kEpi[4] = {0xaa1603e0u, 0xaa1d03efu, 0xa8c179fdu,
                                                         0xd65f03c0u};
                    for (size_t off = chk_off; off < chk_off + 0x500 && off + 16 <= text_size;
                         off += 4) {
                        if (rd32(text_buf, off) == kEpi[0] &&
                            rd32(text_buf, off + 4) == kEpi[1] &&
                            rd32(text_buf, off + 8) == kEpi[2] &&
                            rd32(text_buf, off + 12) == kEpi[3]) {
                            out->check_orient_epilogue_va =
                                text_base_va + static_cast<uint32_t>(off);
                            break;
                        }
                    }

                    // Extract static offsets by order of `ldr xN,[x26,#0x78]; ldr xN,[xN,#imm]`:
                    // 4th -> grid_ctrl, 6th -> model_proc, 9th -> ws_ctrl
                    uint32_t seq[16] = {};
                    int nseq = 0;
                    for (size_t off = chk_off;
                         off < chk_off + 0x400 && off + 8 <= text_size && nseq < 16; off += 4) {
                        if (rd32(text_buf, off) == kEpi[3]) break;
                        uint32_t soff = decode_static_load_pair(text_buf, off, text_size);
                        if (soff) seq[nseq++] = soff;
                    }
                    if (nseq >= 9) {
                        out->static_grid_ctrl_off = seq[3];
                        out->static_model_proc_off = seq[5];
                        out->static_ws_ctrl_off = seq[8];
                    }
                }
            }
        }
    }

    // 4. HotSwap 9 functions via 24-word masked prologues (verified across 8.01.03.308 & 8.01.03.311)
    static constexpr uint32_t kOnModeChange24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd10181ef, 0xf81f83b6, 0xf81f03a1, 0xf81e83a2,
        0xd2800041, 0x940b70c9, 0xaa0003e1, 0xf85e83a0, 0xf81e03a1, 0xb800f020,
        0xf9402f60, 0x97ffdf91, 0xf9403f40, 0xf952dc00, 0xf9402370, 0x6b10001f,
        0x54000061, 0xf9403362, 0x940b6d32, 0xaa1603e1, 0xd2800082, 0xf81e83a0,
    };
    static constexpr uint32_t kWsGenEmpty24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd100e1ef, 0xf81e83a2, 0xf81e03a5, 0xd27c00c0,
        0xf81f03a0, 0xd37ff861, 0xf81f83a1, 0x94434cdf, 0xf81d83a0, 0xf85f83b0,
        0xf85f03be, 0xa90041fe, 0xaa0003e1, 0xf85e83a2, 0x91402f64, 0xf9474884,
        0x9400000d, 0x944349ee, 0xf85e83a1, 0xf8007001, 0xf85e03a1, 0xf800f001,
    };
    static constexpr uint32_t kWsAddScreen24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd10121ef, 0xf81f83a1, 0xf81f03a2, 0xd2800061,
        0x944e7e2f, 0xaa0003e3, 0xf85f83a0, 0xf81e83a3, 0xb800f060, 0xf85f03a1,
        0xb8013061, 0xb8437004, 0x8b1c8084, 0xf81f03a4, 0x91402f61, 0xf9470421,
        0xaa1603e2, 0x944e7f13, 0xf942cb70, 0xf85f03be, 0xa900c1fe, 0xf90001e0,
    };
    static constexpr uint32_t kWsReorder24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd100a1ef, 0xaa0103e0, 0xf81f03a1, 0xb84ff002,
        0x8b1c8042, 0xaa0203e1, 0xf81f83a2, 0x97feb894, 0xf85f03a0, 0xb84fb003,
        0x8b1c8063, 0xf81d83a3, 0xd2800000, 0xf81e03a0, 0xb840b061, 0x93417c22,
        0xeb02001f, 0x5400038a, 0xb840f061, 0x8b1c8021, 0xd37ff804, 0xf81e83a4,
    };
    static constexpr uint32_t kWsBindRemoved24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd100a1ef, 0xf81f83a1, 0xf81f03a2, 0xd2800061,
        0x944e8475, 0xaa0003e4, 0xf85f83a3, 0xf81e83a4, 0xb800f083, 0xf85f03a2,
        0x937f7840, 0xeb80045f, 0x54000060, 0x944e8932, 0xf8007002, 0xb8013080,
        0xaa0303e1, 0xaa0003e2, 0x97ff8564, 0xf81f03a0, 0xb100041f, 0x540002a1,
    };
    static constexpr uint32_t kRxListAdd24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd10041ef, 0xf9400fa3, 0xb8407062, 0x8b1c8042,
        0xf9400ba0, 0xaa1603e1, 0x6b16005f, 0x54000100, 0xb8417044, 0x8b1c8084,
        0xf940f768, 0xf8407089, 0x91402f63, 0xf9474063, 0xd63f0120, 0xf9400fa1,
        0xb840f020, 0x8b1c8000, 0xf9402370, 0x6b10001f, 0x54000220, 0xf85ff002,
    };
    static constexpr uint32_t kRxRefresh24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd10021ef, 0xb840b020, 0x8b1c8000, 0xf81f83a0,
        0x943fcbe5, 0xf85f83a1, 0xaa0003e2, 0x94000005, 0xaa1603e0, 0xaa1d03ef,
        0xa8c179fd, 0xd65f03c0, 0xa9bf79fd, 0xaa0f03fd, 0xd10041ef, 0xaa0103e4,
        0xaa0203e3, 0xf81f83a1, 0xf81f03a2, 0xb8407082, 0x8b1c8042, 0xaa0303e0,
    };
    static constexpr uint32_t kCellUpdOcc24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd10241ef, 0xf81e83a1, 0xf81e03a2, 0xb8413080,
        0xb841f083, 0x8b1c8063, 0x91402770, 0xf9429e10, 0x6b10007f, 0x54000121,
        0xb8423083, 0x8b1c8063, 0x4b030005, 0x8b25cba3, 0xf9400463, 0xaa0303e5,
        0xd2800023, 0x14000003, 0x9100c2c5, 0xd2800003, 0xf81f03a5, 0xd37ff866,
    };
    static constexpr uint32_t kProcRebuild24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xb840b020, 0x8b1c8000, 0xaa0003e1, 0x97fb3db5,
        0xaa1603e0, 0xaa1d03ef, 0xa8c179fd, 0xd65f03c0, 0xa9bf79fd, 0xaa0f03fd,
        0xd100c1ef, 0xaa0103e0, 0xf81e83a1, 0xb8437002, 0x8b1c8042, 0xf81f03a2,
        0xd2800003, 0xaa0203e1, 0xf81f83a3, 0x9437db5a, 0xf85ff001, 0xd34c7c21,
    };
    static constexpr uint32_t kLoadData24[24] = {
        0xa9bf79fd, 0xaa0f03fd, 0xd101a1ef, 0xf81f83b6, 0xf81f03a1, 0xd28000e1,
        0x940b6ed4, 0xaa0003e2, 0xf85f03a1, 0xf81e83a2, 0xb800f041, 0xf9402f60,
        0x97ffdd9c, 0xf9403f40, 0xf9544c00, 0x6b16001f, 0x540001e1, 0xf9403f40,
        0xf94ef000, 0xf9402370, 0x6b10001f, 0x54000061, 0xf97cc762, 0x940b6b39,
    };

    out->on_mode_change_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kOnModeChange24);
    out->load_data_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kLoadData24);
    out->ws_gen_empty_screen_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kWsGenEmpty24);
    out->ws_add_screen_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kWsAddScreen24);
    out->ws_reorder_screens_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kWsReorder24);
    out->ws_bind_screen_removed_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kWsBindRemoved24);
    out->rxlist_add_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kRxListAdd24);
    out->rx_refresh_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kRxRefresh24);
    out->cell_update_occupied_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kCellUpdOcc24);
    out->proc_rebuild_region_va =
        find_unique_by_prologue24(text_buf, text_size, text_base_va, kProcRebuild24);

    // Extract static_model_mgr_off from unique caller pattern of on_mode_change_va (or loadData)
    if (out->on_mode_change_va) {
        auto mc_callers =
            find_bl_callers(text_buf, text_size, text_base_va, out->on_mode_change_va);
        for (uint32_t cva : mc_callers) {
            size_t coff = cva - text_base_va;
            // Look back up to 0x80 bytes for `ldr xN,[x26,#0x78]; ldr xN,[xN,#imm]`
            for (size_t back = 8; back <= 0x80 && coff >= back; back += 4) {
                uint32_t soff = decode_static_load_pair(text_buf, coff - back, text_size);
                if (soff) {
                    out->static_model_mgr_off = soff;
                    break;
                }
            }
            if (out->static_model_mgr_off) break;
        }
    }

    // 4b. Static FontWeight pool offsets (w500, w600, w700) from FontWeight.lerp / switch ladder
    for (size_t off = 12; off + 60 <= text_size; off += 4) {
        if (rd32(text_buf, off) == 0xf107d03fu && rd32(text_buf, off + 20) == 0xf109603fu &&
            rd32(text_buf, off + 40) == 0xf10af03fu) {
            auto dec_pp = [&](size_t p) -> uint32_t {
                uint32_t a0 = rd32(text_buf, p);
                uint32_t a1 = rd32(text_buf, p + 4);
                if ((a0 & 0xFFC003E0u) == 0x91400360u && (a1 & 0xFFC00000u) == 0xf9400000u) {
                    return (((a0 >> 10) & 0xFFFu) << 12) + (((a1 >> 10) & 0xFFFu) << 3);
                }
                return 0;
            };
            uint32_t w5 = dec_pp(off + 8);
            uint32_t w6 = dec_pp(off + 28);
            uint32_t w7 = dec_pp(off + 48);
            if (w5 && w6 && w7) {
                out->w500_pool_off = w5;
                out->w600_pool_off = w6;
                out->w700_pool_off = w7;
                break;
            }
        }
    }

    // 4c. Static "MiSans" fontFamily pool offset: paired with w600_pool_off in TextStyle sites
    if (out->w600_pool_off) {
        uint32_t unique_ff = 0;
        bool ambiguous = false;
        for (size_t off = 0; off + 12 <= text_size; off += 4) {
            uint32_t a0 = rd32(text_buf, off);
            uint32_t a1 = rd32(text_buf, off + 4);
            uint32_t a2 = rd32(text_buf, off + 8);
            if ((a0 & 0xFFC003E0u) != 0x91400360u || (a1 & 0xFFC00000u) != 0xf9400000u) continue;
            uint32_t reg = a0 & 31u;
            if (((a1 >> 5) & 31u) != reg || (a1 & 31u) != reg) continue;
            uint32_t poff = (((a0 >> 10) & 0xFFFu) << 12) + (((a1 >> 10) & 0xFFFu) << 3);
            if (poff != out->w600_pool_off || (a2 & 0xFFFFFC1Fu) != (0xb8023000u | reg)) continue;
            uint32_t xbase = (a2 >> 5) & 31u;
            size_t lo = (off > 32) ? (off - 32) : 0;
            size_t hi = (off + 48 <= text_size) ? (off + 48) : text_size;
            for (size_t k = lo; k + 12 <= hi; k += 4) {
                uint32_t b0 = rd32(text_buf, k);
                uint32_t b1 = rd32(text_buf, k + 4);
                uint32_t b2 = rd32(text_buf, k + 8);
                if ((b0 & 0xFFC003E0u) != 0x91400360u || (b1 & 0xFFC00000u) != 0xf9400000u)
                    continue;
                uint32_t r2 = b0 & 31u;
                if (((b1 >> 5) & 31u) != r2 || (b1 & 31u) != r2) continue;
                if (b2 != (0xb8013000u | (xbase << 5) | r2)) continue;
                uint32_t ffoff = (((b0 >> 10) & 0xFFFu) << 12) + (((b1 >> 10) & 0xFFFu) << 3);
                if (ffoff) {
                    if (unique_ff == 0) unique_ff = ffoff;
                    else if (unique_ff != ffoff) ambiguous = true;
                }
            }
        }
        if (unique_ff && !ambiguous) out->misans_pool_off = unique_ff;
    }

    // 5. Dynamic discovery of all desktop/folder/widget label TextStyle sites
    struct CandSite {
        uint32_t wt_va;
        uint8_t wt_reg;
        uint32_t ff_va;
        uint8_t ff_reg;
        uint32_t wt_off;
        uint32_t ff_off;
    };
    std::vector<CandSite> cands;
    for (size_t off = 0; off + 80 <= text_size; off += 4) {
        uint32_t w0 = rd32(text_buf, off);
        uint32_t w1 = rd32(text_buf, off + 4);
        if ((w0 & 0xFFFFFFE0u) != 0xd29c2b80u || (w1 & 0xFFFFFFE0u) != 0xf2a00060u ||
            (w0 & 31u) != (w1 & 31u)) {
            continue;
        }
        for (size_t j = 2; j < 14 && off + j * 4 < text_size; ++j) {
            uint32_t wj = rd32(text_buf, off + j * 4);
            if ((wj & 0xFFFFFC00u) != 0xb801f000u) continue;
            uint32_t xbase = (wj >> 5) & 31u;
            CandSite cs{};
            for (size_t k = j + 1; k < j + 16 && off + (k + 3) * 4 <= text_size; ++k) {
                uint32_t a0 = rd32(text_buf, off + k * 4);
                uint32_t a1 = rd32(text_buf, off + (k + 1) * 4);
                uint32_t a2 = rd32(text_buf, off + (k + 2) * 4);
                if ((a0 & 0xFFC003E0u) != 0x91400360u || (a1 & 0xFFC00000u) != 0xf9400000u) {
                    continue;
                }
                uint32_t reg = a0 & 31u;
                if (((a1 >> 5) & 31u) != reg || (a1 & 31u) != reg) continue;
                uint32_t hi = (a0 >> 10) & 0xFFFu;
                uint32_t lo = ((a1 >> 10) & 0xFFFu) << 3;
                uint32_t pool_off = (hi << 12) + lo;
                if (a2 == (0xb8023000u | (xbase << 5) | reg)) {
                    cs.wt_va = text_base_va + static_cast<uint32_t>(off + k * 4);
                    cs.wt_reg = static_cast<uint8_t>(reg);
                    cs.wt_off = pool_off;
                } else if (a2 == (0xb8013000u | (xbase << 5) | reg)) {
                    cs.ff_va = text_base_va + static_cast<uint32_t>(off + k * 4);
                    cs.ff_reg = static_cast<uint8_t>(reg);
                    cs.ff_off = pool_off;
                }
            }
            if (cs.wt_va && cs.ff_va) cands.push_back(cs);
            break;
        }
    }

    if (!cands.empty()) {
        size_t best_idx = 0;
        size_t best_cnt = 0;
        for (size_t i = 0; i < cands.size(); ++i) {
            size_t cnt = 0;
            for (size_t j = 0; j < cands.size(); ++j) {
                if (cands[j].wt_off == cands[i].wt_off && cands[j].ff_off == cands[i].ff_off) ++cnt;
            }
            if (cnt > best_cnt) {
                best_cnt = cnt;
                best_idx = i;
            }
        }
        out->stock_wt_pool_off = cands[best_idx].wt_off;
        out->stock_ff_pool_off = cands[best_idx].ff_off;
        for (const auto &cs : cands) {
            if (cs.wt_off == out->stock_wt_pool_off && cs.ff_off == out->stock_ff_pool_off &&
                out->label_site_count < 24) {
                out->label_sites[out->label_site_count++] = {cs.wt_va, cs.wt_reg, cs.ff_va,
                                                             cs.ff_reg};
            }
        }
    }

    return out->build_children_va != 0 && out->toppad_va != 0 && out->snap_va != 0;
}

bool scan_libapp_launcher_orient(const uint8_t *text_buf, size_t text_size,
                                 uint32_t text_base_va, uint32_t *out_fn_va,
                                 uint32_t *out_call_va) {
    if (!text_buf || text_size < 0x1000 || !out_fn_va || !out_call_va) return false;
    *out_fn_va = 0;
    *out_call_va = 0;

    static constexpr uint32_t kRustOrientBody[9] = {
        0x12001c08u, // and w8, w0, #0xff
        0x12001d09u, // and w9, w8, #0xff
        0x29405674u, // ldp w20, w21, [x19]
        0x7100093fu, // cmp w9, #0x2
        0x1a9f17e9u, // cset w9, eq
        0x2a080136u, // orr w22, w9, w8
        0x6b15029fu, // cmp w20, w21
        0x120002c8u, // and w8, w22, #0x1
        0x1a9fa7f3u, // cset w19, lt
    };
    uint32_t body_va = find_unique_exact(text_buf, text_size, text_base_va, kRustOrientBody, 9);
    if (!body_va) return false;

    static constexpr uint32_t kRustPro[4] = {0xa9ba7bfdu, 0xa9016ffcu, 0xa90267fau, 0xa9035ff8u};
    size_t body_off = body_va - text_base_va;
    size_t stop = (body_off > 0x300) ? (body_off - 0x300) : 0;
    for (size_t off = body_off; off >= stop + 16; off -= 4) {
        if (rd32(text_buf, off) == kRustPro[0] && rd32(text_buf, off + 4) == kRustPro[1] &&
            rd32(text_buf, off + 8) == kRustPro[2] && rd32(text_buf, off + 12) == kRustPro[3]) {
            *out_fn_va = text_base_va + static_cast<uint32_t>(off);
            break;
        }
    }
    if (!*out_fn_va) return false;

    auto callers = find_bl_callers(text_buf, text_size, text_base_va, *out_fn_va);
    if (callers.size() == 1) *out_call_va = callers[0];
    return *out_fn_va != 0 && *out_call_va != 0;
}
