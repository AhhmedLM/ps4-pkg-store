#include "arabic_shaper.hpp"

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace arabic {

namespace {

struct Forms {
    uint32_t isolated;
    uint32_t final_form;
    uint32_t initial;
    uint32_t medial;
    bool joins_prev;
    bool joins_next;
};

const std::unordered_map<uint32_t, Forms>& get_forms_table() {
    static const std::unordered_map<uint32_t, Forms> table = {
        { 0x0621, { 0xFE80, 0xFE80, 0xFE80, 0xFE80, false, false } }, // ء
        { 0x0622, { 0xFE81, 0xFE82, 0xFE81, 0xFE82, true,  false } }, // آ
        { 0x0623, { 0xFE83, 0xFE84, 0xFE83, 0xFE84, true,  false } }, // أ
        { 0x0624, { 0xFE85, 0xFE86, 0xFE85, 0xFE86, true,  false } }, // ؤ
        { 0x0625, { 0xFE87, 0xFE88, 0xFE87, 0xFE88, true,  false } }, // إ
        { 0x0626, { 0xFE89, 0xFE8A, 0xFE8B, 0xFE8C, true,  true  } }, // ئ
        { 0x0627, { 0xFE8D, 0xFE8E, 0xFE8D, 0xFE8E, true,  false } }, // ا
        { 0x0628, { 0xFE8F, 0xFE90, 0xFE91, 0xFE92, true,  true  } }, // ب
        { 0x0629, { 0xFE93, 0xFE94, 0xFE93, 0xFE94, true,  false } }, // ة
        { 0x062A, { 0xFE95, 0xFE96, 0xFE97, 0xFE98, true,  true  } }, // ت
        { 0x062B, { 0xFE99, 0xFE9A, 0xFE9B, 0xFE9C, true,  true  } }, // ث
        { 0x062C, { 0xFE9D, 0xFE9E, 0xFE9F, 0xFEA0, true,  true  } }, // ج
        { 0x062D, { 0xFEA1, 0xFEA2, 0xFEA3, 0xFEA4, true,  true  } }, // ح
        { 0x062E, { 0xFEA5, 0xFEA6, 0xFEA7, 0xFEA8, true,  true  } }, // خ
        { 0x062F, { 0xFEA9, 0xFEAA, 0xFEA9, 0xFEAA, true,  false } }, // د
        { 0x0630, { 0xFEAB, 0xFEAC, 0xFEAB, 0xFEAC, true,  false } }, // ذ
        { 0x0631, { 0xFEAD, 0xFEAE, 0xFEAD, 0xFEAE, true,  false } }, // ر
        { 0x0632, { 0xFEAF, 0xFEB0, 0xFEAF, 0xFEB0, true,  false } }, // ز
        { 0x0633, { 0xFEB1, 0xFEB2, 0xFEB3, 0xFEB4, true,  true  } }, // س
        { 0x0634, { 0xFEB5, 0xFEB6, 0xFEB7, 0xFEB8, true,  true  } }, // ش
        { 0x0635, { 0xFEB9, 0xFEBA, 0xFEBB, 0xFEBC, true,  true  } }, // ص
        { 0x0636, { 0xFEBD, 0xFEBE, 0xFEBF, 0xFEC0, true,  true  } }, // ض
        { 0x0637, { 0xFEC1, 0xFEC2, 0xFEC3, 0xFEC4, true,  true  } }, // ط
        { 0x0638, { 0xFEC5, 0xFEC6, 0xFEC7, 0xFEC8, true,  true  } }, // ظ
        { 0x0639, { 0xFEC9, 0xFECA, 0xFECB, 0xFECC, true,  true  } }, // ع
        { 0x063A, { 0xFECD, 0xFECE, 0xFECF, 0xFED0, true,  true  } }, // غ
        { 0x0640, { 0x0640, 0x0640, 0x0640, 0x0640, true,  true  } }, // ـ tatweel
        { 0x0641, { 0xFED1, 0xFED2, 0xFED3, 0xFED4, true,  true  } }, // ف
        { 0x0642, { 0xFED5, 0xFED6, 0xFED7, 0xFED8, true,  true  } }, // ق
        { 0x0643, { 0xFED9, 0xFEDA, 0xFEDB, 0xFEDC, true,  true  } }, // ك
        { 0x0644, { 0xFEDD, 0xFEDE, 0xFEDF, 0xFEE0, true,  true  } }, // ل
        { 0x0645, { 0xFEE1, 0xFEE2, 0xFEE3, 0xFEE4, true,  true  } }, // م
        { 0x0646, { 0xFEE5, 0xFEE6, 0xFEE7, 0xFEE8, true,  true  } }, // ن
        { 0x0647, { 0xFEE9, 0xFEEA, 0xFEEB, 0xFEEC, true,  true  } }, // ه
        { 0x0648, { 0xFEED, 0xFEEE, 0xFEED, 0xFEEE, true,  false } }, // و
        { 0x0649, { 0xFEEF, 0xFEF0, 0xFEEF, 0xFEF0, true,  false } }, // ى
        { 0x064A, { 0xFEF1, 0xFEF2, 0xFEF3, 0xFEF4, true,  true  } }, // ي
    };
    return table;
}

bool is_tashkeel(uint32_t cp) {
    return (cp >= 0x064B && cp <= 0x065F) || cp == 0x0670 || (cp >= 0x06D6 && cp <= 0x06ED);
}

bool is_arabic_cp(uint32_t cp) {
    return (cp >= 0x0600 && cp <= 0x06FF) ||
           (cp >= 0x0750 && cp <= 0x077F) ||
           (cp >= 0xFB50 && cp <= 0xFDFF) ||
           (cp >= 0xFE70 && cp <= 0xFEFF);
}

bool is_ltr_strong(uint32_t cp) {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return true;
    if (cp >= '0' && cp <= '9') return true;
    return false;
}

bool is_ltr_connector(uint32_t cp) {
    return cp == '.' || cp == ':' || cp == '/' || cp == '-' || cp == '_' ||
           cp == '%' || cp == '+' || cp == '=' || cp == '?' || cp == '&' ||
           cp == '#' || cp == '@' || cp == '~';
}

uint32_t mirror_bracket(uint32_t cp) {
    switch (cp) {
        case '(': return ')';
        case ')': return '(';
        case '[': return ']';
        case ']': return '[';
        case '{': return '}';
        case '}': return '{';
        case '<': return '>';
        case '>': return '<';
        case 0x00AB: return 0x00BB; // « »
        case 0x00BB: return 0x00AB;
        default: return cp;
    }
}

std::vector<uint32_t> utf8_to_u32(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x80) {
            out.push_back(c);
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            uint32_t cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
            out.push_back(cp);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            uint32_t cp = ((c & 0x0F) << 12) |
                          ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
                          (static_cast<uint8_t>(s[i + 2]) & 0x3F);
            out.push_back(cp);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            uint32_t cp = ((c & 0x07) << 18) |
                          ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 12) |
                          ((static_cast<uint8_t>(s[i + 2]) & 0x3F) << 6) |
                          (static_cast<uint8_t>(s[i + 3]) & 0x3F);
            out.push_back(cp);
            i += 4;
        } else {
            out.push_back('?');
            i += 1;
        }
    }
    return out;
}

std::string u32_to_utf8(const std::vector<uint32_t>& cps) {
    std::string out;
    out.reserve(cps.size() * 2);
    for (uint32_t cp : cps) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::vector<uint32_t> shape_line_u32(const std::vector<uint32_t>& line) {
    const auto& table = get_forms_table();

    // Strip tashkeel for clean console font rendering while tracking base characters
    std::vector<uint32_t> clean;
    clean.reserve(line.size());
    for (uint32_t cp : line) {
        if (!is_tashkeel(cp)) {
            clean.push_back(cp);
        }
    }

    // Step 1: Contextual Arabic shaping + Lam-Alef ligatures
    std::vector<uint32_t> shaped;
    shaped.reserve(clean.size());
    const size_t n = clean.size();
    for (size_t i = 0; i < n; ++i) {
        uint32_t cp = clean[i];
        auto it = table.find(cp);
        if (it == table.end()) {
            shaped.push_back(cp);
            continue;
        }

        bool prev_joins = false;
        if (i > 0) {
            auto pit = table.find(clean[i - 1]);
            if (pit != table.end() && pit->second.joins_next) {
                prev_joins = true;
            }
        }

        // Check mandatory Lam-Alef ligature
        if (cp == 0x0644 && i + 1 < n) {
            uint32_t next = clean[i + 1];
            uint32_t lig_iso = 0, lig_fin = 0;
            if (next == 0x0622)      { lig_iso = 0xFEF5; lig_fin = 0xFEF6; }
            else if (next == 0x0623) { lig_iso = 0xFEF7; lig_fin = 0xFEF8; }
            else if (next == 0x0625) { lig_iso = 0xFEF9; lig_fin = 0xFEFA; }
            else if (next == 0x0627) { lig_iso = 0xFEFB; lig_fin = 0xFEFC; }
            if (lig_iso != 0) {
                shaped.push_back(prev_joins ? lig_fin : lig_iso);
                ++i; // consume Alef
                continue;
            }
        }

        bool next_joins = false;
        if (i + 1 < n) {
            auto nit = table.find(clean[i + 1]);
            if (nit != table.end() && nit->second.joins_prev) {
                next_joins = true;
            }
        }

        const Forms& f = it->second;
        bool conn_prev = prev_joins && f.joins_prev;
        bool conn_next = next_joins && f.joins_next;

        if (conn_prev && conn_next)      shaped.push_back(f.medial);
        else if (conn_prev)              shaped.push_back(f.final_form);
        else if (conn_next)              shaped.push_back(f.initial);
        else                             shaped.push_back(cp);
    }

    // Step 2: Visual RTL reordering while keeping embedded LTR runs (Latin/digits/URLs) intact
    // Reverse the whole line first, then un-reverse contiguous LTR runs and mirror brackets outside LTR runs.
    std::vector<uint32_t> visual = shaped;
    std::vector<bool> in_ltr(visual.size(), false);

    // Mark LTR spans in logical order
    size_t i = 0;
    while (i < visual.size()) {
        if (is_ltr_strong(visual[i])) {
            size_t start = i;
            size_t end = i + 1;
            size_t j = i + 1;
            while (j < visual.size()) {
                uint32_t c = visual[j];
                if (is_ltr_strong(c)) {
                    end = j + 1;
                    ++j;
                } else if (is_ltr_connector(c) || c == ' ') {
                    // Look ahead to see if another LTR strong char follows before any Arabic char
                    size_t k = j + 1;
                    while (k < visual.size() && (is_ltr_connector(visual[k]) || visual[k] == ' ')) {
                        ++k;
                    }
                    if (k < visual.size() && is_ltr_strong(visual[k])) {
                        // Only absorb space if both sides are Latin/number phrase (not separating distant Arabic clauses)
                        if (c == ' ') {
                            // Keep spaces inside short English phrases/units like "PS4 PKG" or "12.4 MB/s"
                            end = k + 1;
                            j = k + 1;
                            continue;
                        }
                        end = k + 1;
                        j = k + 1;
                        continue;
                    }
                    // Trailing % or + attached to a number like "100%"
                    if (c == '%' || c == '+') {
                        end = j + 1;
                        ++j;
                        continue;
                    }
                    break;
                } else {
                    break;
                }
            }
            for (size_t m = start; m < end; ++m) in_ltr[m] = true;
            i = end;
        } else {
            ++i;
        }
    }

    // Mirror brackets that are NOT part of an LTR run
    for (size_t idx = 0; idx < visual.size(); ++idx) {
        if (!in_ltr[idx]) {
            visual[idx] = mirror_bracket(visual[idx]);
        }
    }

    // Reverse entire line for RTL base direction
    std::reverse(visual.begin(), visual.end());
    std::reverse(in_ltr.begin(), in_ltr.end());

    // Un-reverse each contiguous LTR run so English/numbers/URLs read left-to-right
    size_t p = 0;
    while (p < visual.size()) {
        if (in_ltr[p]) {
            size_t q = p;
            while (q < visual.size() && in_ltr[q]) ++q;
            std::reverse(visual.begin() + p, visual.begin() + q);
            p = q;
        } else {
            ++p;
        }
    }

    return visual;
}

} // namespace

bool contains_arabic(const std::string& utf8) {
    auto cps = utf8_to_u32(utf8);
    for (uint32_t cp : cps) {
        if (is_arabic_cp(cp)) return true;
    }
    return false;
}

std::string shape_for_render(const std::string& utf8) {
    if (utf8.empty() || !contains_arabic(utf8)) {
        return utf8;
    }
    auto cps = utf8_to_u32(utf8);
    std::vector<uint32_t> result;
    result.reserve(cps.size());

    size_t start = 0;
    for (size_t i = 0; i <= cps.size(); ++i) {
        if (i == cps.size() || cps[i] == '\n') {
            std::vector<uint32_t> line(cps.begin() + start, cps.begin() + i);
            bool line_has_ar = false;
            for (uint32_t cp : line) {
                if (is_arabic_cp(cp)) { line_has_ar = true; break; }
            }
            if (line_has_ar) {
                auto shaped = shape_line_u32(line);
                result.insert(result.end(), shaped.begin(), shaped.end());
            } else {
                result.insert(result.end(), line.begin(), line.end());
            }
            if (i < cps.size()) result.push_back('\n');
            start = i + 1;
        }
    }
    return u32_to_utf8(result);
}

} // namespace arabic
