// Adaptive horizontal single-row / multi-row flex-wrap page slicer for PIME.
//
// Keeps short-word input compact on a single horizontal strip (honoring the
// scheme's `page_size`, 5 by default), while automatically expanding long-text
// sentence input across up to 4 wrapped rows (up to 9 labeled slots `1..9`) so
// long sentences never collapse a page down to only 1-2 visible candidates.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "ui/candidate_window.h"

namespace pimewin {

inline constexpr uint32_t kMaxHorizontalWrapRows = 4u;
inline constexpr uint32_t kHorizontalWrapRowCells = 68u;
inline constexpr uint32_t kHorizontalArrowCells = 8u;

inline bool IsWideDisplayChar(wchar_t c) {
    const uint32_t v = static_cast<uint32_t>(c);
    return (v >= 0x1100 && v <= 0x115F) || (v >= 0x2E80 && v <= 0x303E) ||
           (v >= 0x3041 && v <= 0x33FF) || (v >= 0x3400 && v <= 0x4DBF) ||
           (v >= 0x4E00 && v <= 0x9FFF) || (v >= 0xA000 && v <= 0xA4CF) ||
           (v >= 0xAC00 && v <= 0xD7A3) || (v >= 0xF900 && v <= 0xFAFF) ||
           (v >= 0xFE30 && v <= 0xFE4F) || (v >= 0xFF00 && v <= 0xFF60) ||
           (v >= 0xFFE0 && v <= 0xFFE6);
}

// Rough display width in half-width cells: a CJK/full-width glyph counts as 2,
// ASCII/half-width counts as 1.
inline uint32_t DisplayCells(const std::wstring& text) {
    uint32_t cells = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t c = text[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size()) {
            ++i;
            cells += 2;
        } else {
            cells += IsWideDisplayChar(c) ? 2 : 1;
        }
    }
    return cells ? cells : 1;
}

inline uint32_t CandidateBoxCells(const CandidateItem& item, bool show_labels) {
    const uint32_t text_w = DisplayCells(item.text);
    const uint32_t comment_w =
        item.comment.empty()
            ? 0u
            : (1u + std::min<uint32_t>(DisplayCells(item.comment), 36u));
    const uint32_t chrome_w = show_labels ? 5u : 3u;
    return text_w + comment_w + chrome_w;
}

struct PageSliceResult {
    uint32_t page = 0;
    uint32_t page_start = 0;
    bool has_next = false;
    int visual_rows = 1;
    std::vector<CandidateItem> items;
    std::vector<int> item_rows;
    std::vector<float> item_centers;
};

inline PageSliceResult ComputeCandidatePageSlice(
    const std::vector<CandidateItem>& all_items, uint32_t requested_page,
    uint32_t page_size, bool vertical, bool show_labels, bool v_mode) {
    PageSliceResult out;
    const uint32_t total = static_cast<uint32_t>(all_items.size());
    if (total == 0) return out;

    const uint32_t reference = page_size ? page_size : 5u;
    uint32_t start = 0;
    uint32_t page = 0;

    std::vector<int> rows;
    std::vector<float> centers;
    rows.reserve(9);
    centers.reserve(9);

    for (;;) {
        rows.clear();
        centers.clear();
        uint32_t count = 0;
        int page_rows = 1;

        if (vertical) {
            count = std::min<uint32_t>(reference, total - start);
            page_rows = static_cast<int>(count);
            for (uint32_t i = 0; i < count; ++i) {
                rows.push_back(static_cast<int>(i));
                centers.push_back(0.0f);
            }
        } else {
            const uint32_t n_single =
                std::min<uint32_t>(reference, total - start);
            const bool single_arrows =
                (page > 0) || (start + n_single < total);
            const uint32_t single_base = std::max<uint32_t>(70u, reference * 10u);
            const uint32_t single_limit =
                single_arrows && single_base > kHorizontalArrowCells
                    ? (single_base - kHorizontalArrowCells)
                    : single_base;

            uint32_t single_sum = 0;
            for (uint32_t i = 0; i < n_single; ++i) {
                single_sum += CandidateBoxCells(all_items[start + i], show_labels);
            }

            if (single_sum <= single_limit) {
                // Short/medium phrase: everything fits cleanly on 1 horizontal strip.
                count = n_single;
                page_rows = 1;
                float cursor_x = 0.0f;
                for (uint32_t i = 0; i < count; ++i) {
                    const float w = static_cast<float>(
                        CandidateBoxCells(all_items[start + i], show_labels));
                    rows.push_back(0);
                    centers.push_back(cursor_x + w * 0.5f);
                    cursor_x += w;
                }
            } else {
                // Long-text flex-wrap mode: expand up to 4 rows and up to 9
                // labeled candidates (respecting smaller explicit page_size < 5).
                const uint32_t wrap_cap =
                    reference >= 5u ? 9u : std::min<uint32_t>(9u, reference);
                uint32_t row = 0;
                uint32_t row_used = 0;
                while (start + count < total && count < wrap_cap) {
                    const uint32_t w = CandidateBoxCells(
                        all_items[start + count], show_labels);
                    if (count == 0) {
                        rows.push_back(0);
                        centers.push_back(static_cast<float>(w) * 0.5f);
                        row_used = w;
                        ++count;
                        continue;
                    }
                    const bool more_after =
                        (page > 0) || (start + count + 1 < total);
                    const uint32_t row_limit =
                        (row + 1 == kMaxHorizontalWrapRows && more_after)
                            ? (kHorizontalWrapRowCells - kHorizontalArrowCells)
                            : kHorizontalWrapRowCells;
                    if (row_used + w <= row_limit) {
                        rows.push_back(static_cast<int>(row));
                        centers.push_back(static_cast<float>(row_used) +
                                          static_cast<float>(w) * 0.5f);
                        row_used += w;
                        ++count;
                    } else {
                        if (row + 1 >= kMaxHorizontalWrapRows) {
                            break;
                        }
                        ++row;
                        rows.push_back(static_cast<int>(row));
                        centers.push_back(static_cast<float>(w) * 0.5f);
                        row_used = w;
                        ++count;
                    }
                }
                page_rows = static_cast<int>(row) + 1;
            }
        }

        const bool last = start + count >= total;
        if (page == requested_page || last) {
            out.page = page;
            out.page_start = start;
            out.has_next = !last;
            out.visual_rows = std::max(1, page_rows);
            out.items.assign(all_items.begin() + start,
                             all_items.begin() + start + count);
            if (show_labels) {
                const wchar_t first = v_mode ? L'a' : L'1';
                for (size_t i = 0; i < out.items.size(); ++i) {
                    out.items[i].label =
                        i < 9u
                            ? std::wstring(1, static_cast<wchar_t>(first + i))
                            : std::wstring();
                }
            }
            out.item_rows = std::move(rows);
            out.item_centers = std::move(centers);
            return out;
        }
        start += count;
        ++page;
    }
}

}  // namespace pimewin
