#include "ui.hpp"
#include "arabic_shaper.hpp"
#include "pkg_installer.hpp"
#include "theme.hpp"
#include "../third_party/qrcodegen.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>

namespace {

enum FontFileIdx {
    FF_REG = 0,
    FF_MED = 1,
    FF_BOLD = 2,
    FF_EXB = 3,
    FF_COUNT = 4
};

std::array<std::vector<uint8_t>, FF_COUNT> g_font_ram;
bool g_fonts_preloaded = false;

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return !out.empty();
}

TTF_Font* open_ram_font(FontFileIdx idx, int pt_size) {
    const auto& buf = g_font_ram[idx];
    if (buf.empty()) return nullptr;
    SDL_RWops* rw = SDL_RWFromConstMem(buf.data(), static_cast<int>(buf.size()));
    if (!rw) return nullptr;
    return TTF_OpenFontRW(rw, 1, pt_size);
}

inline void set_color(SDL_Renderer* r, SDL_Color c) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
}

// Fast deterministic xorshift32 for authentic matte film grain noise
uint32_t xorshift32(uint32_t& state) {
    uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

std::string truncate_utf8(const std::string& s, size_t max_chars) {
    size_t chars = 0;
    size_t i = 0;
    while (i < s.size() && chars < max_chars) {
        uint8_t c = static_cast<uint8_t>(s[i]);
        if (c < 0x80) i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else i += 4;
        ++chars;
    }
    if (i >= s.size()) return s;
    return s.substr(0, i) + "...";
}

SDL_Color category_tint(const std::string& cat) {
    if (cat == "Tools")     return { 24,  76,  52, 255 };
    if (cat == "Apps")      return { 22,  58,  72, 255 };
    if (cat == "Emulators") return { 56,  42,  82, 255 };
    if (cat == "Media")     return { 76,  46,  32, 255 };
    return { 26, 62, 50, 255 };
}

} // namespace

AppUI::AppUI(AppConfig& cfg, CatalogManager& catalog, DownloadManager& dl, WebBridgeServer& bridge, LanShareManager& lan)
    : cfg_(cfg), catalog_(catalog), dl_(dl), bridge_(bridge), lan_(lan) {}

AppUI::~AppUI() {
    shutdown();
}

bool AppUI::preload_fonts_into_ram(const std::string& assets_dir) {
    if (g_fonts_preloaded) return true;
    if (!read_file_bytes(assets_dir + "/fonts/Tajawal-Regular.ttf",   g_font_ram[FF_REG]))  return false;
    if (!read_file_bytes(assets_dir + "/fonts/Tajawal-Medium.ttf",    g_font_ram[FF_MED]))  return false;
    if (!read_file_bytes(assets_dir + "/fonts/Tajawal-Bold.ttf",      g_font_ram[FF_BOLD])) return false;
    if (!read_file_bytes(assets_dir + "/fonts/Tajawal-ExtraBold.ttf", g_font_ram[FF_EXB]))  return false;
    g_fonts_preloaded = true;
    return true;
}

bool AppUI::init(SDL_Renderer* renderer, const std::string& assets_dir) {
    r_ = renderer;
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);

    if (!preload_fonts_into_ram(assets_dir)) {
        std::fprintf(stderr, "Failed to preload Tajawal fonts from %s\n", assets_dir.c_str());
        return false;
    }

    fonts_[F_XS]    = open_ram_font(FF_REG,  theme::FONT_XS);
    fonts_[F_SM]    = open_ram_font(FF_MED,  theme::FONT_SM);
    fonts_[F_MD]    = open_ram_font(FF_BOLD, theme::FONT_MD);
    fonts_[F_LG]    = open_ram_font(FF_BOLD, theme::FONT_LG);
    fonts_[F_XL]    = open_ram_font(FF_EXB,  theme::FONT_XL);
    fonts_[F_TITLE] = open_ram_font(FF_EXB,  theme::FONT_TITLE);

    for (int i = 0; i < F_COUNT; ++i) {
        if (!fonts_[i]) {
            std::fprintf(stderr, "Failed to load font slot %d: %s\n", i, TTF_GetError());
            return false;
        }
#if SDL_TTF_VERSION_ATLEAST(2, 20, 0)
        // Keep HarfBuzz direction strictly LTR so our custom Arabic shaper + BiDi
        // renders identically on both Host Linux (SDL_ttf 2.22) and PS4 (SDL_ttf 2.0.15).
        TTF_SetFontDirection(fonts_[i], TTF_DIRECTION_LTR);
#endif
    }

    create_matte_grain_bg();
    cached_ip_ = pkg_installer::get_local_ip();
    config::get_disk_space(cfg_.download_dir, cached_free_bytes_, cached_total_bytes_);
    return true;
}

void AppUI::shutdown() {
    updater_.stop();
    clear_text_cache();
    if (bg_tex_) {
        SDL_DestroyTexture(bg_tex_);
        bg_tex_ = nullptr;
    }
    for (int i = 0; i < F_COUNT; ++i) {
        if (fonts_[i]) {
            TTF_CloseFont(fonts_[i]);
            fonts_[i] = nullptr;
        }
    }
}

void AppUI::create_matte_grain_bg() {
    // Use Power-of-Two (512x256) ARGB8888 texture (exact same pixel format as SDL_ttf)
    // so PS4 Piglet OpenGL ES 2.0 never hits NPOT/format mismatch white-texture bugs.
    const int w = 512;
    const int h = 256;
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return;

    if (SDL_MUSTLOCK(surf)) SDL_LockSurface(surf);
    auto* px = static_cast<uint32_t*>(surf->pixels);
    const int stride = surf->pitch / 4;
    const SDL_PixelFormat* fmt = surf->format;
    uint32_t rng = 0x5A17C3E9U;

    const float gx1 = w * 0.18f, gy1 = h * 0.10f, r1 = w * 0.65f;
    const float gx2 = w * 0.88f, gy2 = h * 0.92f, r2 = w * 0.58f;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float d1 = std::hypot(x - gx1, y - gy1) / r1;
            float t1 = std::max(0.0f, 1.0f - d1);
            t1 = t1 * t1 * t1 * 0.16f;

            float d2 = std::hypot(x - gx2, y - gy2) / r2;
            float t2 = std::max(0.0f, 1.0f - d2);
            t2 = t2 * t2 * 0.10f;

            int noise = static_cast<int>((xorshift32(rng) & 0x1F)) - 16; // [-16..+15]
            int grain = (noise * 5) / 16; // subtle matte paper/film grain

            int rv = std::clamp(8  + static_cast<int>(46  * t1 + 14 * t2) + grain, 0, 255);
            int gv = std::clamp(10 + static_cast<int>(204 * t1 + 36 * t2) + grain, 0, 255);
            int bv = std::clamp(12 + static_cast<int>(113 * t1 + 42 * t2) + grain, 0, 255);

            px[y * stride + x] = SDL_MapRGBA(fmt, static_cast<uint8_t>(rv), static_cast<uint8_t>(gv), static_cast<uint8_t>(bv), 255);
        }
    }
    if (SDL_MUSTLOCK(surf)) SDL_UnlockSurface(surf);

    bg_tex_ = SDL_CreateTextureFromSurface(r_, surf);
    if (bg_tex_) {
        SDL_SetTextureBlendMode(bg_tex_, SDL_BLENDMODE_NONE);
        SDL_SetTextureColorMod(bg_tex_, 255, 255, 255);
        SDL_SetTextureAlphaMod(bg_tex_, 255);
    }
    SDL_FreeSurface(surf);
}

void AppUI::clear_text_cache() {
    for (auto& [k, entry] : text_cache_) {
        if (entry.tex) SDL_DestroyTexture(entry.tex);
    }
    text_cache_.clear();
}

void AppUI::prune_text_cache() {
    // Only called at the VERY START of AppUI::render() before any SDL_RenderCopy in the new frame!
    // Never destroys textures used in the last 4 frames so PS4 Piglet GLES2 command buffers never
    // reference a freed GL texture (major cause of CE-34878-0 crashes during active downloads!).
    if (text_cache_.size() <= 140) return;

    for (auto it = text_cache_.begin(); it != text_cache_.end(); ) {
        if (frame_counter_ >= it->second.last_used_frame + 4) {
            if (it->second.tex) SDL_DestroyTexture(it->second.tex);
            it = text_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

AppUI::TextEntry AppUI::get_text(FontSlot slot, const std::string& utf8, SDL_Color col) {
    if (utf8.empty() || !fonts_[slot] || !r_) return {};

    // Clamp overly long dynamic strings (e.g. long URLs/errors) so TTF_RenderUTF8_Blended
    // NEVER exceeds PS4 Piglet GLES2's 4096px GL_MAX_TEXTURE_SIZE limit!
    std::string safe_utf8 = (utf8.size() > 240) ? truncate_utf8(utf8, 140) : utf8;

    char key_hdr[32];
    std::snprintf(key_hdr, sizeof(key_hdr), "%d|%02X%02X%02X%02X|", static_cast<int>(slot), col.r, col.g, col.b, col.a);
    std::string key = std::string(key_hdr) + safe_utf8;

    auto it = text_cache_.find(key);
    if (it != text_cache_.end()) {
        it->second.last_used_frame = frame_counter_;
        return it->second;
    }

    std::string shaped = arabic::shape_for_render(safe_utf8);
    if (shaped.empty()) return {};
    SDL_Surface* surf = TTF_RenderUTF8_Blended(fonts_[slot], shaped.c_str(), col);
    if (!surf) return {};

    SDL_Texture* tex = nullptr;
    int sw = surf->w;
    int sh = surf->h;
    if (sw > 0 && sh > 0 && sw <= 3840 && sh <= 1024) {
        tex = SDL_CreateTextureFromSurface(r_, surf);
    }
    SDL_FreeSurface(surf);
    if (!tex) return {};

    TextEntry entry{tex, sw, sh, frame_counter_};
    text_cache_[key] = entry;
    return entry;
}

void AppUI::draw_text(FontSlot slot, const std::string& utf8, int x, int y, SDL_Color col, int align) {
    TextEntry e = get_text(slot, utf8, col);
    if (!e.tex) return;
    SDL_Rect dst{x, y, e.w, e.h};
    if (align == 1) dst.x = x - e.w / 2;
    else if (align == 2) dst.x = x - e.w;
    SDL_RenderCopy(r_, e.tex, nullptr, &dst);
}

void AppUI::draw_text_clipped(FontSlot slot, const std::string& utf8, int x, int y, int max_w, SDL_Color col, int align) {
    TextEntry e = get_text(slot, utf8, col);
    if (!e.tex) return;
    int draw_w = std::min(e.w, max_w);
    SDL_Rect src{0, 0, draw_w, e.h};
    // For RTL Arabic, keep right-hand side (beginning of Arabic sentence) when clipping!
    if (e.w > max_w && arabic::contains_arabic(utf8)) {
        src.x = e.w - max_w;
    }
    SDL_Rect dst{x, y, draw_w, e.h};
    if (align == 1) dst.x = x - draw_w / 2;
    else if (align == 2) dst.x = x - draw_w;
    SDL_RenderCopy(r_, e.tex, &src, &dst);
}

void AppUI::draw_filled_circle(int cx, int cy, int radius, SDL_Color col) {
    set_color(r_, col);
    for (int dy = -radius; dy <= radius; ++dy) {
        int dx = static_cast<int>(std::sqrt(static_cast<double>(radius * radius - dy * dy)));
        SDL_RenderDrawLine(r_, cx - dx, cy + dy, cx + dx, cy + dy);
    }
}

void AppUI::draw_rounded_box(int x, int y, int w, int h, int radius, SDL_Color fill) {
    if (w <= 0 || h <= 0) return;
    int rad = std::min(radius, std::min(w / 2, h / 2));
    set_color(r_, fill);

    SDL_Rect center{x, y + rad, w, h - 2 * rad};
    SDL_RenderFillRect(r_, &center);
    SDL_Rect top_r{x + rad, y, w - 2 * rad, rad};
    SDL_RenderFillRect(r_, &top_r);
    SDL_Rect bot_r{x + rad, y + h - rad, w - 2 * rad, rad};
    SDL_RenderFillRect(r_, &bot_r);

    // Rounded corners via scanlines
    for (int dy = 0; dy < rad; ++dy) {
        int dx = static_cast<int>(std::sqrt(static_cast<double>(rad * rad - (rad - dy) * (rad - dy))));
        // Top-left & Top-right
        SDL_RenderDrawLine(r_, x + rad - dx, y + dy, x + rad, y + dy);
        SDL_RenderDrawLine(r_, x + w - rad - 1, y + dy, x + w - rad - 1 + dx, y + dy);
        // Bottom-left & Bottom-right
        SDL_RenderDrawLine(r_, x + rad - dx, y + h - 1 - dy, x + rad, y + h - 1 - dy);
        SDL_RenderDrawLine(r_, x + w - rad - 1, y + h - 1 - dy, x + w - rad - 1 + dx, y + h - 1 - dy);
    }
}

void AppUI::draw_rounded_border(int x, int y, int w, int h, int radius, SDL_Color border, int thickness) {
    set_color(r_, border);
    for (int t = 0; t < thickness; ++t) {
        int bx = x + t, by = y + t, bw = w - 2 * t, bh = h - 2 * t;
        int rad = std::max(0, std::min(radius - t, std::min(bw / 2, bh / 2)));
        // Straight edges
        SDL_RenderDrawLine(r_, bx + rad, by, bx + bw - rad - 1, by);
        SDL_RenderDrawLine(r_, bx + rad, by + bh - 1, bx + bw - rad - 1, by + bh - 1);
        SDL_RenderDrawLine(r_, bx, by + rad, bx, by + bh - rad - 1);
        SDL_RenderDrawLine(r_, bx + bw - 1, by + rad, bx + bw - 1, by + bh - rad - 1);

        // Quarter-circle corner arcs
        for (int deg = 0; deg <= 90; deg += 3) {
            double rad_a = deg * 3.14159265 / 180.0;
            int ox = static_cast<int>(std::round(rad * std::cos(rad_a)));
            int oy = static_cast<int>(std::round(rad * std::sin(rad_a)));
            SDL_RenderDrawPoint(r_, bx + rad - ox, by + rad - oy);
            SDL_RenderDrawPoint(r_, bx + bw - 1 - rad + ox, by + rad - oy);
            SDL_RenderDrawPoint(r_, bx + rad - ox, by + bh - 1 - rad + oy);
            SDL_RenderDrawPoint(r_, bx + bw - 1 - rad + ox, by + bh - 1 - rad + oy);
        }
    }
}

void AppUI::draw_pill(int x, int y, int w, int h, SDL_Color bg, SDL_Color border, FontSlot slot, const std::string& label, SDL_Color fg) {
    draw_rounded_box(x, y, w, h, h / 2, bg);
    if (border.a > 0) draw_rounded_border(x, y, w, h, h / 2, border, 1);
    TextEntry e = get_text(slot, label, fg);
    if (e.tex) {
        SDL_Rect dst{x + (w - e.w) / 2, y + (h - e.h) / 2 + 1, e.w, e.h};
        SDL_RenderCopy(r_, e.tex, nullptr, &dst);
    }
}

void AppUI::draw_ps_button(int cx, int cy, int rad, SDL_Color ring_col, const std::string& sym) {
    draw_filled_circle(cx, cy, rad, theme::SURFACE_ELEVATED);
    // Crisp ring outline
    set_color(r_, ring_col);
    for (int deg = 0; deg < 360; deg += 4) {
        double a = deg * 3.14159265 / 180.0;
        int px = cx + static_cast<int>(std::round((rad - 1) * std::cos(a)));
        int py = cy + static_cast<int>(std::round((rad - 1) * std::sin(a)));
        SDL_RenderDrawPoint(r_, px, py);
        int px2 = cx + static_cast<int>(std::round(rad * std::cos(a)));
        int py2 = cy + static_cast<int>(std::round(rad * std::sin(a)));
        SDL_RenderDrawPoint(r_, px2, py2);
    }
    TextEntry e = get_text(F_XS, sym, ring_col);
    if (e.tex) {
        SDL_Rect dst{cx - e.w / 2, cy - e.h / 2 + 1, e.w, e.h};
        SDL_RenderCopy(r_, e.tex, nullptr, &dst);
    }
}

void AppUI::draw_cube_logo(int cx, int cy, int rad) {
    // Isometric emerald PKG cube brand emblem
    SDL_Point pts[7];
    for (int i = 0; i < 6; ++i) {
        double a = (60.0 * i - 90.0) * 3.14159265 / 180.0;
        pts[i].x = cx + static_cast<int>(std::round(rad * std::cos(a)));
        pts[i].y = cy + static_cast<int>(std::round(rad * std::sin(a)));
    }
    pts[6] = pts[0];
    draw_filled_circle(cx, cy, rad - 2, {18, 34, 28, 220});
    set_color(r_, theme::ACCENT);
    SDL_RenderDrawLines(r_, pts, 7);
    // Inner cube spokes
    SDL_RenderDrawLine(r_, cx, cy, pts[1].x, pts[1].y);
    SDL_RenderDrawLine(r_, cx, cy, pts[3].x, pts[3].y);
    SDL_RenderDrawLine(r_, cx, cy, pts[5].x, pts[5].y);
    // Center emerald download dot
    draw_filled_circle(cx, cy, rad / 3, theme::ACCENT);
}

std::string AppUI::tr(const char* ar, const char* en) const {
    return cfg_.is_arabic() ? std::string(ar) : std::string(en);
}

std::string AppUI::localize_category(const std::string& cat) const {
    if (!cfg_.is_arabic()) return cat;
    if (cat == "All")       return "الكل";
    if (cat == "Apps")      return "التطبيقات";
    if (cat == "Tools")     return "الأدوات";
    if (cat == "Emulators") return "المحاكيات";
    if (cat == "Media")     return "الوسائط";
    if (cat == "Games")     return "الألعاب";
    return cat;
}

std::vector<CatalogItem> AppUI::filtered_catalog() const {
    auto all = catalog_.items_snapshot();
    auto cats = catalog_.categories_snapshot();
    if (cats.empty() || category_idx_ <= 0 || category_idx_ >= static_cast<int>(cats.size())) {
        return all;
    }
    std::string target = cats[category_idx_];
    std::vector<CatalogItem> out;
    for (const auto& item : all) {
        if (item.category == target) out.push_back(item);
    }
    return out;
}

void AppUI::set_tab(AppTab tab) {
    tab_ = tab;
    modal_open_ = false;
}

void AppUI::open_first_modal_for_preview() {
    auto items = filtered_catalog();
    if (!items.empty()) {
        modal_item_ = items[0];
        modal_open_ = true;
    }
}

void AppUI::show_toast(const std::string& msg, uint32_t now_ms) {
    if (msg.empty()) return;
    toast_msg_ = msg;
    toast_until_ms_ = now_ms + 4200;
}

void AppUI::handle_input(InputAction act, uint32_t now_ms) {
    if (act == InputAction::None) return;

    // Modal intercept
    if (modal_open_) {
        if (act == InputAction::Circle) {
            modal_open_ = false;
        } else if (act == InputAction::Cross) {
            dl_.enqueue(
                modal_item_.display_title(cfg_.is_arabic()),
                modal_item_.pkg_url,
                modal_item_.title_id,
                modal_item_.size_bytes
            );
            modal_open_ = false;
            tab_ = AppTab::Downloads;
            dl_sel_ = 0;
            dl_scroll_ = 0;
        } else if (act == InputAction::Square) {
            std::string title = modal_item_.display_title(cfg_.is_arabic());
            dl_.enqueue(title, modal_item_.pkg_url, modal_item_.title_id, modal_item_.size_bytes);
            int total = 0;
            int ok = lan_.push_to_all_peers(title, modal_item_.pkg_url, modal_item_.title_id, modal_item_.size_bytes, {}, &total);
            modal_open_ = false;
            tab_ = AppTab::Downloads;
            dl_sel_ = 0;
            dl_scroll_ = 0;
            if (total > 0) {
                show_toast(cfg_.is_arabic()
                    ? ("تم الإرسال لهذا الجهاز + " + std::to_string(ok) + "/" + std::to_string(total) + " أجهزة PS4")
                    : ("Sent to this PS4 + " + std::to_string(ok) + "/" + std::to_string(total) + " peers"), now_ms);
            } else {
                show_toast(tr("بدأ التثبيت هنا (لا توجد أجهزة PS4 أخرى مكتشفة)", "Started here (no other PS4 peers found)"), now_ms);
            }
        }
        return;
    }

    // Global L1 / R1 Top Console Bar switching
    if (act == InputAction::L1) {
        int t = (static_cast<int>(tab_) + static_cast<int>(AppTab::Count) - 1) % static_cast<int>(AppTab::Count);
        tab_ = static_cast<AppTab>(t);
        return;
    }
    if (act == InputAction::R1) {
        int t = (static_cast<int>(tab_) + 1) % static_cast<int>(AppTab::Count);
        tab_ = static_cast<AppTab>(t);
        return;
    }

    if (tab_ == AppTab::Store) {
        auto cats = catalog_.categories_snapshot();
        auto items = filtered_catalog();
        const int n = static_cast<int>(items.size());
        const int cols = 4;

        if (act == InputAction::L2 && !cats.empty()) {
            category_idx_ = (category_idx_ + static_cast<int>(cats.size()) - 1) % static_cast<int>(cats.size());
            store_sel_ = 0;
            store_scroll_row_ = 0;
        } else if (act == InputAction::R2 && !cats.empty()) {
            category_idx_ = (category_idx_ + 1) % static_cast<int>(cats.size());
            store_sel_ = 0;
            store_scroll_row_ = 0;
        } else if (act == InputAction::Triangle) {
            catalog_.fetch_async(cfg_.active_source_url(), cfg_.active_source_name());
            show_toast(tr("جاري تحديث المعرض...", "Refreshing catalog..."), now_ms);
        } else if (n > 0) {
            if (act == InputAction::Right && store_sel_ + 1 < n) store_sel_++;
            else if (act == InputAction::Left && store_sel_ > 0) store_sel_--;
            else if (act == InputAction::Down && store_sel_ + cols < n) store_sel_ += cols;
            else if (act == InputAction::Up && store_sel_ - cols >= 0) store_sel_ -= cols;
            else if (act == InputAction::Cross) {
                modal_item_ = items[store_sel_];
                modal_open_ = true;
            }
            int cur_row = store_sel_ / cols;
            if (cur_row < store_scroll_row_) store_scroll_row_ = cur_row;
            if (cur_row >= store_scroll_row_ + 2) store_scroll_row_ = cur_row - 1;
        }
    } else if (tab_ == AppTab::Downloads) {
        auto tasks = dl_.tasks_snapshot();
        const int n = static_cast<int>(tasks.size());
        if (dl_sel_ >= n) dl_sel_ = std::max(0, n - 1);

        if (act == InputAction::Options) {
            if (dl_.active_count() > 0) {
                dl_.pause_all();
                show_toast(tr("تم إيقاف جميع التحميلات مؤقتاً", "Paused all downloads"), now_ms);
            } else {
                dl_.resume_all();
                show_toast(tr("تم استئناف جميع التحميلات", "Resumed all downloads"), now_ms);
            }
        } else if (n > 0) {
            if (act == InputAction::Down && dl_sel_ + 1 < n) dl_sel_++;
            else if (act == InputAction::Up && dl_sel_ > 0) dl_sel_--;
            else if (act == InputAction::Cross) {
                dl_.toggle_pause_resume(tasks[dl_sel_].id);
            } else if (act == InputAction::Triangle) {
                dl_.retry_task(tasks[dl_sel_].id);
                show_toast(tr("إعادة المحاولة...", "Retrying task..."), now_ms);
            } else if (act == InputAction::Square) {
                dl_.remove_task(tasks[dl_sel_].id, true);
                show_toast(tr("تم حذف المهمة وملفاتها المؤقتة", "Removed task and temp files"), now_ms);
            }

            if (dl_sel_ < dl_scroll_) dl_scroll_ = dl_sel_;
            if (dl_sel_ >= dl_scroll_ + 5) dl_scroll_ = dl_sel_ - 4;
        }
    } else if (tab_ == AppTab::Lan) {
        auto peers = lan_.peers_snapshot();
        auto items = lan_viewing_peer_ ? lan_peer_items_ : lan_.local_library_snapshot();
        const int pn = static_cast<int>(peers.size());
        const int in = static_cast<int>(items.size());
        if (lan_peer_sel_ >= pn) lan_peer_sel_ = std::max(0, pn - 1);
        if (lan_item_sel_ >= in) lan_item_sel_ = std::max(0, in - 1);

        if (act == InputAction::Triangle) {
            lan_.send_discovery_probe();
            if (lan_viewing_peer_ && !lan_active_peer_ip_.empty()) {
                std::string err;
                lan_peer_items_ = lan_.fetch_peer_library(lan_active_peer_ip_, lan_active_peer_port_, &err);
            }
            show_toast(tr("جاري البحث عن أجهزة PS4 على الشبكة...", "Scanning LAN for PS4 consoles..."), now_ms);
        } else if (act == InputAction::Right || act == InputAction::Left) {
            lan_focus_pane_ = (lan_focus_pane_ == 0) ? 1 : 0;
        } else if (act == InputAction::Circle && lan_viewing_peer_) {
            lan_viewing_peer_ = false;
            lan_focus_pane_ = 0;
            lan_item_sel_ = 0;
            lan_item_scroll_ = 0;
        } else if (lan_focus_pane_ == 0) {
            if (act == InputAction::Down && lan_peer_sel_ + 1 < pn) lan_peer_sel_++;
            else if (act == InputAction::Up && lan_peer_sel_ > 0) lan_peer_sel_--;
            else if (act == InputAction::Cross && pn > 0) {
                std::string err;
                lan_active_peer_ip_ = peers[lan_peer_sel_].ip;
                lan_active_peer_port_ = peers[lan_peer_sel_].port;
                lan_peer_items_ = lan_.fetch_peer_library(lan_active_peer_ip_, lan_active_peer_port_, &err);
                lan_viewing_peer_ = true;
                lan_focus_pane_ = 1;
                lan_item_sel_ = 0;
                lan_item_scroll_ = 0;
                if (!err.empty()) {
                    show_toast(tr("تعذر قراءة مكتبة الجهاز: ", "Peer error: ") + err, now_ms);
                } else {
                    show_toast(tr("تم فتح مكتبة: ", "Opened library: ") + lan_active_peer_ip_, now_ms);
                }
            }
        } else {
            if (act == InputAction::Down && lan_item_sel_ + 1 < in) lan_item_sel_++;
            else if (act == InputAction::Up && lan_item_sel_ > 0) lan_item_sel_--;
            else if (act == InputAction::Cross && in > 0) {
                const auto& it = items[lan_item_sel_];
                if (lan_viewing_peer_) {
                    // Pull from peer PS4 and stream-install directly on this PS4!
                    dl_.enqueue(it.title, it.pkg_url, it.title_id, it.size_bytes);
                    tab_ = AppTab::Downloads;
                    dl_sel_ = 0;
                    dl_scroll_ = 0;
                    show_toast(tr("بدأ النقل والتثبيت المباشر من الجهاز الآخر!", "Pulling & stream-installing from peer PS4!"), now_ms);
                } else {
                    // Local item: push to all discovered peers
                    int total = 0;
                    int ok = lan_.push_to_all_peers(it.title, it.pkg_url, it.title_id, it.size_bytes, {}, &total);
                    show_toast(total > 0
                        ? (cfg_.is_arabic()
                            ? ("تم إرسال اللعبة إلى " + std::to_string(ok) + "/" + std::to_string(total) + " أجهزة PS4")
                            : ("Sent game to " + std::to_string(ok) + "/" + std::to_string(total) + " PS4 peers"))
                        : tr("لا توجد أجهزة PS4 أخرى مكتشفة حالياً", "No other PS4 peers discovered yet"), now_ms);
                }
            } else if (act == InputAction::Square && in > 0 && !lan_viewing_peer_) {
                const auto& it = items[lan_item_sel_];
                int total = 0;
                int ok = lan_.push_to_all_peers(it.title, it.pkg_url, it.title_id, it.size_bytes, {}, &total);
                show_toast(total > 0
                    ? (cfg_.is_arabic()
                        ? ("تم إرسال اللعبة إلى " + std::to_string(ok) + "/" + std::to_string(total) + " أجهزة PS4")
                        : ("Sent game to " + std::to_string(ok) + "/" + std::to_string(total) + " PS4 peers"))
                    : tr("لا توجد أجهزة PS4 أخرى مكتشفة حالياً", "No other PS4 peers discovered yet"), now_ms);
            }
            if (lan_item_sel_ < lan_item_scroll_) lan_item_scroll_ = lan_item_sel_;
            if (lan_item_sel_ >= lan_item_scroll_ + 5) lan_item_scroll_ = lan_item_sel_ - 4;
        }
    } else if (tab_ == AppTab::WebBridge) {
        if (act == InputAction::Triangle) {
            cached_ip_ = pkg_installer::get_local_ip();
            show_toast(tr("تم تحديث عنوان الشبكة", "Network IP refreshed"), now_ms);
        }
    } else if (tab_ == AppTab::Settings) {
        constexpr int SETTINGS_COUNT = 8;
        if (act == InputAction::Down) settings_sel_ = (settings_sel_ + 1) % SETTINGS_COUNT;
        else if (act == InputAction::Up) settings_sel_ = (settings_sel_ + SETTINGS_COUNT - 1) % SETTINGS_COUNT;
        else if (act == InputAction::Triangle) {
            update_toast_shown_ = false;
            updater_.check_async();
            show_toast(tr("جاري فحص التحديثات من GitHub...", "Checking GitHub for updates..."), now_ms);
        } else if (act == InputAction::Cross || act == InputAction::Left || act == InputAction::Right) {
            int delta = (act == InputAction::Left) ? -1 : 1;
            switch (settings_sel_) {
                case 0: { // Check Update / Install Update from GitHub
                    UpdateInfo u = updater_.snapshot();
                    if (u.update_available && !u.download_url.empty()) {
                        dl_.enqueue(
                            "PS4 PKG Store " + u.latest_version,
                            u.download_url,
                            "PKGS00001",
                            0
                        );
                        tab_ = AppTab::Downloads;
                        dl_sel_ = 0;
                        dl_scroll_ = 0;
                        show_toast(tr("بدأ تحميل وتثبيت التحديث الجديد!", "Downloading & installing update!"), now_ms);
                    } else if (!u.checking) {
                        update_toast_shown_ = false;
                        updater_.check_async();
                        show_toast(tr("جاري فحص التحديثات من GitHub...", "Checking GitHub for updates..."), now_ms);
                    }
                    return;
                }
                case 1: // Language
                    cfg_.language = cfg_.is_arabic() ? "en" : "ar";
                    break;
                case 2: // Active Store Source
                    {
                        std::string surl, sname;
                        bool changed = false;
                        {
                            std::lock_guard<std::mutex> clk(config::mutex());
                            if (!cfg_.sources.empty()) {
                                int sz = static_cast<int>(cfg_.sources.size());
                                cfg_.active_source_index = (cfg_.active_source_index + sz + delta) % sz;
                                surl = cfg_.sources[cfg_.active_source_index].url;
                                sname = cfg_.sources[cfg_.active_source_index].name;
                                changed = true;
                            }
                        }
                        if (changed) {
                            catalog_.fetch_async(surl, sname);
                        }
                    }
                    break;
                case 3: // Storage location (Internal HDD vs USB0)
                    {
                        std::string new_dir;
                        {
                            std::lock_guard<std::mutex> clk(config::mutex());
                            if (cfg_.download_dir.find("/mnt/usb0") != std::string::npos) {
                                cfg_.download_dir = cfg_.data_dir + "/pkgs";
                            } else {
                                cfg_.download_dir = "/mnt/usb0/ps4_pkg_store";
                            }
                            new_dir = cfg_.download_dir;
                        }
                        config::ensure_dir(new_dir);
                    }
                    break;
                case 4:
                    cfg_.stream_install = !cfg_.stream_install;
                    break;
                case 5:
                    cfg_.direct_https_bgft = !cfg_.direct_https_bgft;
                    break;
                case 6:
                    cfg_.auto_delete_after_install = !cfg_.auto_delete_after_install;
                    break;
                case 7:
                    cfg_.auto_resume_on_boot = !cfg_.auto_resume_on_boot;
                    break;
            }
            {
                std::lock_guard<std::mutex> clk(config::mutex());
                config::save(cfg_);
            }
            show_toast(tr("تم حفظ الإعدادات", "Settings saved"), now_ms);
        }
    }
}

void AppUI::render(uint32_t now_ms) {
    ++frame_counter_;
    // Safe frame-boundary eviction: NEVER destroys textures mid-frame while Piglet GLES2 batches are active!
    prune_text_cache();

    // Lazy one-time LAN library scan only when the user actually opens the LAN tab
    if (tab_ == AppTab::Lan && !lan_scanned_once_) {
        lan_scanned_once_ = true;
        lan_.scan_local_pkgs();
    }

    // Periodic disk space & toast poll
    if (now_ms - last_disk_check_ms_ > 5000 || last_disk_check_ms_ == 0) {
        std::string dl_dir;
        {
            std::lock_guard<std::mutex> clk(config::mutex());
            dl_dir = cfg_.download_dir;
        }
        config::get_disk_space(dl_dir, cached_free_bytes_, cached_total_bytes_);
        last_disk_check_ms_ = now_ms;
    }
    std::string dl_toast = dl_.last_toast();
    if (!dl_toast.empty()) show_toast(dl_toast, now_ms);

    // Notify user once when an async GitHub update check finishes
    if (!update_toast_shown_) {
        UpdateInfo u = updater_.snapshot();
        if (u.checked && !u.checking) {
            update_toast_shown_ = true;
            if (!u.error.empty()) {
                show_toast(tr("فشل فحص التحديثات: ", "Update check failed: ") + u.error, now_ms);
            } else if (u.update_available) {
                show_toast(cfg_.is_arabic()
                    ? ("تحديث جديد متوفر: " + u.latest_version + " — اضغط × للتحميل فوراً")
                    : ("Update available: " + u.latest_version + " — Press X to install"), now_ms);
            } else {
                show_toast(cfg_.is_arabic()
                    ? (std::string("أنت على أحدث إصدار (v") + APP_VERSION_STR + ")")
                    : (std::string("You are on the latest version (v") + APP_VERSION_STR + ")"), now_ms);
            }
        }
    }

    // 1. Always clear framebuffer to dark obsidian first, then draw Matte Grain backdrop
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_NONE);
    set_color(r_, theme::BG_OBSIDIAN);
    SDL_RenderClear(r_);
    SDL_SetRenderDrawBlendMode(r_, SDL_BLENDMODE_BLEND);

    if (bg_tex_) {
        SDL_Rect full{0, 0, theme::SCREEN_W, theme::SCREEN_H};
        SDL_RenderCopy(r_, bg_tex_, nullptr, &full);
    }

    // 2. Top Console Navigation Bar (L1 / R1)
    render_top_bar(now_ms);

    // 3. Active Tab Content
    switch (tab_) {
        case AppTab::Store:     render_store_tab(now_ms); break;
        case AppTab::Downloads: render_downloads_tab(now_ms); break;
        case AppTab::Lan:       render_lan_tab(now_ms); break;
        case AppTab::WebBridge: render_web_bridge_tab(now_ms); break;
        case AppTab::Settings:  render_settings_tab(now_ms); break;
        default: break;
    }

    // 4. Bottom DualShock 4 Legend Bar
    render_bottom_bar();

    // 5. Modal Overlay (if open)
    if (modal_open_) {
        render_detail_modal(now_ms);
    }

    // 6. Toast Overlay
    render_toast(now_ms);
}

void AppUI::render_top_bar(uint32_t) {
    const int bx = theme::SAFE_X;
    const int by = theme::SAFE_Y;
    const int bw = theme::CONTENT_W;
    const int bh = theme::TOP_BAR_H;

    draw_rounded_box(bx, by, bw, bh, 18, theme::SURFACE_GLASS);
    draw_rounded_border(bx, by, bw, bh, 18, theme::BORDER_SUBTLE, 1);

    // Left: Brand Logo & Title
    draw_cube_logo(bx + 42, by + bh / 2, 22);
    draw_text(F_LG, "PS4 PKG STORE", bx + 78, by + 16, theme::TEXT_PRIMARY, 0);
    draw_text(F_XS, "MATTE DIRECT", bx + 78, by + 48, theme::ACCENT, 0);

    // Center: [L1]  Store | Downloads | LAN | Web Bridge | Settings  [R1]
    const char* tab_ar[5] = { "المعرض", "التحميلات", "الشبكة", "جسر الجوال", "الإعدادات" };
    const char* tab_en[5] = { "Store", "Downloads", "LAN Share", "Web Bridge", "Settings" };

    const int tab_w = 154;
    const int tab_gap = 10;
    const int strip_w = 5 * tab_w + 4 * tab_gap;
    const int strip_x = bx + (bw - strip_w) / 2 - 10;
    const int tab_y = by + 15;
    const int tab_h = 52;

    // L1 Shoulder Bumper Pill
    draw_pill(strip_x - 66, by + 23, 52, 36, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, "L1", theme::TEXT_SECONDARY);

    int active_dls = dl_.active_count();
    int peer_cnt = static_cast<int>(lan_.peers_snapshot().size());
    for (int i = 0; i < 5; ++i) {
        int tx = strip_x + i * (tab_w + tab_gap);
        bool active = (static_cast<int>(tab_) == i);
        std::string label = cfg_.is_arabic() ? tab_ar[i] : tab_en[i];
        if (i == 1 && active_dls > 0) {
            label += " (" + std::to_string(active_dls) + ")";
        } else if (i == 2 && peer_cnt > 0) {
            label += " (" + std::to_string(peer_cnt) + ")";
        }
        if (active) {
            draw_rounded_box(tx, tab_y, tab_w, tab_h, 14, {22, 46, 34, 240});
            draw_rounded_border(tx, tab_y, tab_w, tab_h, 14, theme::ACCENT, 2);
            draw_text(F_MD, label, tx + tab_w / 2, tab_y + 11, theme::TEXT_PRIMARY, 1);
            draw_rounded_box(tx + 30, tab_y + tab_h - 5, tab_w - 60, 4, 2, theme::ACCENT);
        } else {
            draw_rounded_box(tx, tab_y, tab_w, tab_h, 14, theme::SURFACE_ELEVATED);
            draw_text(F_SM, label, tx + tab_w / 2, tab_y + 13, theme::TEXT_MUTED, 1);
        }
    }

    // R1 Shoulder Bumper Pill
    draw_pill(strip_x + strip_w + 14, by + 23, 52, 36, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, "R1", theme::TEXT_SECONDARY);

    // Right: Free Space & LAN IP Capsule
    int rx = bx + bw - 22;
    std::string free_str = cached_total_bytes_ > 0 ? config::format_bytes(cached_free_bytes_) : "HDD";
    draw_pill(rx - 148, by + 22, 148, 38, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, free_str, theme::ACCENT);
    draw_text(F_XS, cached_ip_, rx - 164, by + 29, theme::TEXT_MUTED, 2);
}

void AppUI::render_bottom_bar() {
    const int bx = theme::SAFE_X;
    const int by = theme::SCREEN_H - theme::SAFE_Y - theme::BOTTOM_BAR_H;
    const int bw = theme::CONTENT_W;
    const int bh = theme::BOTTOM_BAR_H;

    draw_rounded_box(bx, by, bw, bh, 14, theme::SURFACE_GLASS);
    draw_rounded_border(bx, by, bw, bh, 14, theme::BORDER_DIM, 1);

    int x = bx + 28;
    const int cy = by + bh / 2;

    auto add_hint = [&](SDL_Color col, const std::string& sym, const std::string& label) {
        draw_ps_button(x + 14, cy, 15, col, sym);
        draw_text(F_XS, label, x + 38, cy - 11, theme::TEXT_SECONDARY, 0);
        TextEntry e = get_text(F_XS, label, theme::TEXT_SECONDARY);
        x += 38 + e.w + 34;
    };

    if (tab_ == AppTab::Store) {
        add_hint(theme::BTN_CROSS,    "X", tr("التفاصيل والتحميل", "Details & Download"));
        add_hint(theme::BTN_TRIANGLE, "^", tr("تحديث المعرض", "Refresh Store"));
        draw_pill(x, cy - 15, 76, 30, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, "L2/R2", theme::TEXT_SECONDARY);
        draw_text(F_XS, tr("التصنيف", "Category"), x + 86, cy - 11, theme::TEXT_SECONDARY, 0);
    } else if (tab_ == AppTab::Downloads) {
        add_hint(theme::BTN_CROSS,    "X", tr("إيقاف / استئناف / تثبيت", "Pause / Resume / Install"));
        add_hint(theme::BTN_TRIANGLE, "^", tr("إعادة المحاولة", "Retry"));
        add_hint(theme::BTN_SQUARE,   "[]", tr("حذف المهمة", "Remove"));
        draw_pill(x, cy - 15, 92, 30, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, "OPTIONS", theme::TEXT_SECONDARY);
        draw_text(F_XS, tr("إيقاف / استئناف الكل", "Pause / Resume All"), x + 102, cy - 11, theme::TEXT_SECONDARY, 0);
    } else if (tab_ == AppTab::Lan) {
        add_hint(theme::BTN_CROSS,    "X", lan_viewing_peer_ ? tr("تثبيت من الجهاز الآخر", "Install From Peer") : tr("فتح / إرسال لكل الأجهزة", "Open / Push All"));
        add_hint(theme::BTN_TRIANGLE, "^", tr("بحث عن أجهزة PS4", "Scan LAN PS4s"));
        if (lan_viewing_peer_) {
            add_hint(theme::BTN_CIRCLE, "O", tr("العودة لمكتبتي", "Back to Local"));
        }
    } else if (tab_ == AppTab::WebBridge) {
        add_hint(theme::BTN_TRIANGLE, "^", tr("تحديث عنوان IP", "Refresh LAN IP"));
    } else if (tab_ == AppTab::Settings) {
        add_hint(theme::BTN_CROSS,    "X", tr("تغيير الإعداد", "Toggle / Cycle"));
    }

    // Right side global tab hint
    std::string nav_hint = tr("التنقل بين التبويبات", "Switch Tabs");
    draw_text(F_XS, nav_hint, bx + bw - 108, cy - 11, theme::TEXT_MUTED, 2);
    draw_pill(bx + bw - 96, cy - 15, 74, 30, theme::SURFACE_ELEVATED, theme::ACCENT_DIM, F_XS, "L1/R1", theme::ACCENT);
}

void AppUI::render_store_tab(uint32_t) {
    const int x0 = theme::SAFE_X;
    const int y0 = theme::CONTENT_TOP;
    const int w0 = theme::CONTENT_W;

    // 1. Category Filter Bar (height 50px)
    auto cats = catalog_.categories_snapshot();
    int cx = x0;
    draw_pill(cx, y0 + 6, 46, 34, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, "L2", theme::TEXT_MUTED);
    cx += 58;

    for (int i = 0; i < static_cast<int>(cats.size()); ++i) {
        std::string label = localize_category(cats[i]);
        TextEntry te = get_text(F_SM, label, theme::TEXT_PRIMARY);
        int pw = std::max(106, te.w + 38);
        bool active = (i == category_idx_);
        draw_pill(
            cx, y0 + 2, pw, 42,
            active ? theme::ACCENT : theme::SURFACE_BASE,
            active ? theme::ACCENT_BRIGHT : theme::BORDER_SUBTLE,
            F_SM, label,
            active ? theme::TEXT_ON_ACCENT : theme::TEXT_SECONDARY
        );
        cx += pw + 12;
    }
    draw_pill(cx, y0 + 6, 46, 34, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_XS, "R2", theme::TEXT_MUTED);

    // Active catalog source badge on right
    std::string src_label = catalog_.is_loading()
        ? tr("جاري المزامنة...", "Syncing...")
        : catalog_.active_source_name();
    draw_text_clipped(F_XS, src_label, x0 + w0 - 6, y0 + 11, 460, theme::TEXT_MUTED, 2);

    // 2. 4x2 Balanced Console Card Grid
    auto items = filtered_catalog();
    const int grid_y = y0 + 62;
    const int cols = 4;
    const int rows_visible = 2;
    const int gap_x = 22;
    const int gap_y = 22;
    const int card_w = (w0 - (cols - 1) * gap_x) / cols;       // ~435px
    const int card_h = (theme::CONTENT_BOTTOM - grid_y - gap_y) / rows_visible; // ~334px

    if (items.empty()) {
        draw_rounded_box(x0, grid_y, w0, 320, 20, theme::SURFACE_BASE);
        draw_text(F_LG, tr("لا توجد حزم في هذا التصنيف حالياً", "No packages found in this category"),
                  x0 + w0 / 2, grid_y + 135, theme::TEXT_MUTED, 1);
        return;
    }

    if (store_sel_ >= static_cast<int>(items.size())) store_sel_ = static_cast<int>(items.size()) - 1;

    for (int r = 0; r < rows_visible; ++r) {
        for (int c = 0; c < cols; ++c) {
            int idx = (store_scroll_row_ + r) * cols + c;
            if (idx >= static_cast<int>(items.size())) break;

            const auto& item = items[idx];
            bool focused = (idx == store_sel_);

            int px = x0 + c * (card_w + gap_x);
            int py = grid_y + r * (card_h + gap_y);
            int lift = focused ? -4 : 0;

            // Outer emerald ambient focus halo
            if (focused) {
                draw_rounded_box(px - 4, py + lift - 4, card_w + 8, card_h + 8, 22, theme::ACCENT_GLOW);
            }

            // Card Matte Surface
            draw_rounded_box(px, py + lift, card_w, card_h, 18, focused ? theme::SURFACE_HOVER : theme::SURFACE_BASE);
            draw_rounded_border(px, py + lift, card_w, card_h, 18, focused ? theme::ACCENT : theme::BORDER_DIM, focused ? 3 : 1);

            // Top Artwork / Category Banner
            const int banner_h = 134;
            SDL_Color tint = category_tint(item.category);
            draw_rounded_box(px + 10, py + lift + 10, card_w - 20, banner_h, 13, tint);
            // Subtle dark gradient sheen at bottom of banner
            draw_rounded_box(px + 10, py + lift + 10 + banner_h - 40, card_w - 20, 40, 10, {8, 12, 14, 150});

            // Geometric package emblem in banner center
            draw_cube_logo(px + card_w / 2, py + lift + 10 + banner_h / 2 - 4, 32);

            // Top-left category pill & Top-right size pill
            draw_pill(px + 20, py + lift + 20, 108, 30, {8, 12, 14, 210}, theme::BORDER_SUBTLE, F_XS, localize_category(item.category), theme::TEXT_PRIMARY);
            draw_pill(px + card_w - 122, py + lift + 20, 102, 30, {10, 26, 18, 220}, theme::ACCENT_DIM, F_XS, item.size_label, theme::ACCENT_BRIGHT);

            // Bottom-left Title ID chip inside banner
            draw_text(F_XS, item.title_id + "  •  " + item.version, px + 22, py + lift + banner_h - 20, theme::TEXT_SECONDARY, 0);

            // Lower Info Area (RTL-aware alignment)
            const int text_y = py + lift + banner_h + 22;
            const int text_pad = 18;
            const int text_w = card_w - text_pad * 2;
            bool ar = cfg_.is_arabic();
            int align = ar ? 2 : 0;
            int tx = ar ? (px + card_w - text_pad) : (px + text_pad);

            draw_text_clipped(F_MD, item.display_title(ar), tx, text_y, text_w, theme::TEXT_PRIMARY, align);
            draw_text_clipped(F_XS, truncate_utf8(item.display_desc(ar), 54), tx, text_y + 40, text_w, theme::TEXT_MUTED, align);

            // Footer action line
            const int foot_y = py + lift + card_h - 46;
            if (focused) {
                draw_pill(px + 16, foot_y, card_w - 32, 34, theme::ACCENT, theme::ACCENT_BRIGHT, F_XS,
                          tr("×  تحميل وتثبيت مباشر", "X  Download & Install"), theme::TEXT_ON_ACCENT);
            } else {
                draw_text_clipped(F_XS, item.author, tx, foot_y + 4, text_w, theme::TEXT_MUTED, align);
            }
        }
    }
}

void AppUI::render_downloads_tab(uint32_t) {
    const int x0 = theme::SAFE_X;
    const int y0 = theme::CONTENT_TOP;
    const int w0 = theme::CONTENT_W;

    auto tasks = dl_.tasks_snapshot();

    // Header strip
    draw_rounded_box(x0, y0, w0, 58, 14, theme::SURFACE_BASE);
    draw_rounded_border(x0, y0, w0, 58, 14, theme::BORDER_DIM, 1);

    std::string hdr_title = tr("طابور التحميل والتثبيت المباشر", "Direct Stream-Install Queue") +
                            " (" + std::to_string(tasks.size()) + ")";
    draw_text(F_MD, hdr_title, cfg_.is_arabic() ? (x0 + w0 - 22) : (x0 + 22), y0 + 14, theme::TEXT_PRIMARY, cfg_.is_arabic() ? 2 : 0);

    bool has_direct_bgft = false;
    for (const auto& t : tasks) {
        if (t.stream_mode && !t.via_proxy && t.state == TaskState::Downloading) {
            has_direct_bgft = true;
            break;
        }
    }
    std::string resume_badge = has_direct_bgft
        ? tr("تثبيت مباشر نشط • أغلق التطبيق (PS) للسرعة القصوى!", "Direct BGFT Active • Close App (PS) for MAX Speed!")
        : (cfg_.stream_install
            ? tr("تثبيت أثناء التحميل • بدون ضعف المساحة", "Installs While Downloading • 1x Space")
            : tr("يدعم الاستئناف تلقائياً بعد إطفاء الجهاز", "Auto-Resumes After Power Off"));
    draw_pill(cfg_.is_arabic() ? (x0 + 18) : (x0 + w0 - 460), y0 + 11, 442, 36,
              has_direct_bgft ? SDL_Color{22, 68, 42, 245} : SDL_Color{18, 42, 30, 230},
              has_direct_bgft ? theme::ACCENT : theme::ACCENT_DIM, F_XS, resume_badge, theme::ACCENT_BRIGHT);

    const int list_y = y0 + 74;
    if (tasks.empty()) {
        draw_rounded_box(x0, list_y, w0, 420, 20, theme::SURFACE_BASE);
        draw_rounded_border(x0, list_y, w0, 420, 20, theme::BORDER_DIM, 1);
        draw_cube_logo(x0 + w0 / 2, list_y + 130, 44);
        draw_text(F_LG, tr("لا توجد تحميلات في الطابور حالياً", "No active downloads yet"),
                  x0 + w0 / 2, list_y + 205, theme::TEXT_PRIMARY, 1);
        draw_text(F_SM, tr("اختر حزمة من المعرض أو أرسل رابط PKG مباشر من جوالك عبر تبويب جسر الجوال",
                           "Pick a package from the Store or send a direct PKG URL from your phone via Web Bridge"),
                  x0 + w0 / 2, list_y + 256, theme::TEXT_MUTED, 1);
        return;
    }

    if (dl_sel_ >= static_cast<int>(tasks.size())) dl_sel_ = static_cast<int>(tasks.size()) - 1;

    const int row_h = 128;
    const int row_gap = 14;
    const int visible = 5;

    for (int i = 0; i < visible; ++i) {
        int idx = dl_scroll_ + i;
        if (idx >= static_cast<int>(tasks.size())) break;

        const auto& t = tasks[idx];
        bool focused = (idx == dl_sel_);
        int ry = list_y + i * (row_h + row_gap);

        if (focused) {
            draw_rounded_box(x0 - 3, ry - 3, w0 + 6, row_h + 6, 19, theme::ACCENT_GLOW);
        }
        draw_rounded_box(x0, ry, w0, row_h, 16, focused ? theme::SURFACE_HOVER : theme::SURFACE_BASE);
        draw_rounded_border(x0, ry, w0, row_h, 16, focused ? theme::ACCENT : theme::BORDER_DIM, focused ? 2 : 1);

        // Status badge styling
        SDL_Color st_bg = theme::SURFACE_ELEVATED;
        SDL_Color st_fg = theme::TEXT_SECONDARY;
        std::string st_txt;
        switch (t.state) {
            case TaskState::Queued:
                st_bg = theme::INFO_BG; st_fg = theme::INFO;
                st_txt = tr("في الانتظار", "QUEUED"); break;
            case TaskState::Downloading:
                st_bg = {16, 48, 32, 255}; st_fg = theme::ACCENT_BRIGHT;
                st_txt = t.stream_mode
                    ? tr("تحميل وتثبيت مباشر", "STREAM INSTALL")
                    : tr("جاري التحميل", "DOWNLOADING");
                break;
            case TaskState::Paused:
                st_bg = theme::WARNING_BG; st_fg = theme::WARNING;
                st_txt = tr("متوقف مؤقتاً", "PAUSED"); break;
            case TaskState::Downloaded:
                st_bg = theme::INFO_BG; st_fg = theme::INFO;
                st_txt = tr("جاهز للتثبيت", "READY TO INSTALL"); break;
            case TaskState::Installing:
                st_bg = {18, 54, 38, 255}; st_fg = theme::ACCENT_BRIGHT;
                st_txt = tr("جاري التثبيت", "INSTALLING"); break;
            case TaskState::Installed:
                st_bg = theme::ACCENT; st_fg = theme::TEXT_ON_ACCENT;
                st_txt = tr("تم التثبيت", "INSTALLED"); break;
            case TaskState::Error:
                st_bg = theme::DANGER_BG; st_fg = theme::DANGER;
                st_txt = tr("خطأ", "ERROR"); break;
        }

        // Top row: Title + Status Badge
        bool ar = cfg_.is_arabic();
        draw_text_clipped(F_MD, t.title, ar ? (x0 + w0 - 24) : (x0 + 24), ry + 16, w0 - 320, theme::TEXT_PRIMARY, ar ? 2 : 0);
        draw_pill(ar ? (x0 + 22) : (x0 + w0 - 236), ry + 14, 214, 34, st_bg, st_fg, F_XS, st_txt, st_fg);

        // Middle: Matte Progress Bar
        const int bar_x = x0 + 24;
        const int bar_y = ry + 62;
        const int bar_w = w0 - 48;
        const int bar_h = 14;
        draw_rounded_box(bar_x, bar_y, bar_w, bar_h, 7, theme::BG_OBSIDIAN);
        float ratio = t.progress_ratio();
        int fill_w = static_cast<int>(bar_w * ratio);
        if (fill_w > 0) {
            SDL_Color bar_col = (t.state == TaskState::Error) ? theme::DANGER :
                                (t.state == TaskState::Paused ? theme::WARNING : theme::ACCENT);
            draw_rounded_box(bar_x, bar_y, std::max(14, fill_w), bar_h, 7, bar_col);
        }

        // Bottom metadata line: bytes, percentage, speed/ETA or error
        int pct = static_cast<int>(std::round(ratio * 100.0f));
        std::string left_meta = config::format_bytes(t.downloaded_bytes) + " / " +
                                (t.total_bytes > 0 ? config::format_bytes(t.total_bytes) : "...") +
                                "   (" + std::to_string(pct) + "%)";
        if (t.stream_mode && t.state != TaskState::Installed) {
            if (t.is_archive) {
                left_meta += "   •   BGFT 1x (Archive)";
            } else if (t.via_proxy) {
                if (t.state == TaskState::Downloading && t.ram_buffer_percent >= 0) {
                    left_meta += "   •   RAM " + std::to_string(t.ram_buffer_percent) + "%";
                    if (t.ram_buffer_full) {
                        left_meta += " FULL (OS BGFT Cap)";
                    } else if (t.upstream_speed_bps > 1.0) {
                        left_meta += " • Net " + config::format_bytes(static_cast<uint64_t>(t.upstream_speed_bps)) + "/s";
                    }
                } else {
                    left_meta += "   •   BGFT 1x (RAM Proxy)";
                }
            } else {
                left_meta += "   •   Direct BGFT (Close App / Rest Mode = MAX)";
            }
        } else if (t.supports_range && t.state != TaskState::Installed) {
            left_meta += "   •   HTTP Range";
        }
        draw_text(F_XS, left_meta, bar_x, ry + 88, theme::TEXT_SECONDARY, 0);

        std::string right_meta;
        if (!t.error_message.empty()) {
            right_meta = t.error_message;
        } else if (t.state == TaskState::Downloading && t.speed_bps > 1.0) {
            right_meta = config::format_bytes(static_cast<uint64_t>(t.speed_bps)) + "/s";
            if (t.total_bytes > t.downloaded_bytes) {
                uint64_t rem = t.total_bytes - t.downloaded_bytes;
                uint64_t eta_sec = static_cast<uint64_t>(rem / t.speed_bps);
                char ebuf[64];
                std::snprintf(ebuf, sizeof(ebuf), "  •  ETA %llum %02llus",
                              static_cast<unsigned long long>(eta_sec / 60),
                              static_cast<unsigned long long>(eta_sec % 60));
                right_meta += ebuf;
            }
        } else if (t.state == TaskState::Downloading) {
            right_meta = (t.downloaded_bytes == 0) ? "Buffering..." : "0 B/s";
        } else if (t.state == TaskState::Installing) {
            right_meta = std::to_string(t.install_percent) + "% BGFT";
        } else if (!t.title_id.empty()) {
            right_meta = t.title_id;
        }
        draw_text_clipped(F_XS, right_meta, bar_x + bar_w, ry + 88, 620,
                          t.state == TaskState::Error ? theme::DANGER : theme::ACCENT_BRIGHT, 2);
    }
}

void AppUI::render_lan_tab(uint32_t) {
    const int x0 = theme::SAFE_X;
    const int y0 = theme::CONTENT_TOP;
    const int w0 = theme::CONTENT_W;
    const int h0 = theme::CONTENT_H;

    const int left_w = 540;
    const int gap = 24;
    const int right_x = x0 + left_w + gap;
    const int right_w = w0 - left_w - gap;
    bool ar = cfg_.is_arabic();

    auto peers = lan_.peers_snapshot();
    auto items = lan_viewing_peer_ ? lan_peer_items_ : lan_.local_library_snapshot();

    // Left Panel: Discovered PS4 Consoles on LAN
    draw_rounded_box(x0, y0, left_w, h0, 20, theme::SURFACE_BASE);
    draw_rounded_border(x0, y0, left_w, h0, 20, lan_focus_pane_ == 0 ? theme::ACCENT : theme::BORDER_SUBTLE, lan_focus_pane_ == 0 ? 2 : 1);

    draw_text(F_LG, tr("أجهزة PS4 على الشبكة", "PS4 Consoles on LAN"), x0 + left_w / 2, y0 + 26, theme::TEXT_PRIMARY, 1);
    std::string my_share = tr("جهازك يشارك: ", "Sharing locally: ") + std::to_string(lan_.local_library_snapshot().size()) +
                           tr(" حزمة", " pkg(s)");
    draw_pill(x0 + 36, y0 + 74, left_w - 72, 36, {16, 46, 30, 230}, theme::ACCENT_DIM, F_XS, my_share, theme::ACCENT_BRIGHT);

    if (peers.empty()) {
        draw_cube_logo(x0 + left_w / 2, y0 + 240, 38);
        draw_text(F_MD, tr("لم يتم اكتشاف أجهزة أخرى بعد", "No other PS4 consoles found"),
                  x0 + left_w / 2, y0 + 310, theme::TEXT_SECONDARY, 1);
        draw_text(F_XS, tr("افتح PS4 PKG Store على الجهاز الثاني", "Open PS4 PKG Store on the 2nd PS4"),
                  x0 + left_w / 2, y0 + 356, theme::TEXT_MUTED, 1);
        draw_text(F_XS, tr("أو أضف عنوان IP يدوياً من جسر الجوال", "or add its IP manually via Web Bridge"),
                  x0 + left_w / 2, y0 + 388, theme::TEXT_MUTED, 1);
        draw_pill(x0 + 68, y0 + 450, left_w - 136, 42, theme::SURFACE_ELEVATED, theme::ACCENT_DIM, F_XS,
                  tr("[△]  بحث الآن عن الأجهزة", "[△]  Scan LAN Now"), theme::ACCENT);
    } else {
        if (lan_peer_sel_ >= static_cast<int>(peers.size())) lan_peer_sel_ = static_cast<int>(peers.size()) - 1;
        int py = y0 + 130;
        const int ph = 104;
        for (int i = 0; i < static_cast<int>(peers.size()) && i < 5; ++i) {
            const auto& p = peers[i];
            bool focused = (lan_focus_pane_ == 0 && i == lan_peer_sel_);
            bool active_peer = (lan_viewing_peer_ && lan_active_peer_ip_ == p.ip);
            int ry = py + i * (ph + 12);

            draw_rounded_box(x0 + 20, ry, left_w - 40, ph, 14, focused ? theme::SURFACE_HOVER : theme::SURFACE_ELEVATED);
            draw_rounded_border(x0 + 20, ry, left_w - 40, ph, 14,
                                focused ? theme::ACCENT : (active_peer ? theme::ACCENT_DIM : theme::BORDER_DIM),
                                focused ? 2 : 1);

            draw_text_clipped(F_MD, p.name, x0 + 38, ry + 16, left_w - 190, theme::TEXT_PRIMARY, 0);
            std::string cnt_str = std::to_string(p.shared_count) + tr(" حزمة", " PKG");
            draw_pill(x0 + left_w - 148, ry + 14, 110, 32, {18, 48, 32, 230}, theme::ACCENT_DIM, F_XS, cnt_str, theme::ACCENT_BRIGHT);

            std::string sub = p.ip + ":" + std::to_string(p.port);
            if (!p.free_space.empty()) sub += "  •  " + p.free_space;
            draw_text(F_XS, sub, x0 + 38, ry + 58, theme::TEXT_MUTED, 0);
        }
    }

    // Right Panel: Peer Library (when opened) OR This PS4's Shared Library
    draw_rounded_box(right_x, y0, right_w, h0, 20, theme::SURFACE_BASE);
    draw_rounded_border(right_x, y0, right_w, h0, 20, lan_focus_pane_ == 1 ? theme::ACCENT : theme::BORDER_SUBTLE, lan_focus_pane_ == 1 ? 2 : 1);

    std::string rtitle = lan_viewing_peer_
        ? (tr("مكتبة الجهاز: ", "Peer Library: ") + lan_active_peer_ip_)
        : tr("الألعاب والحزم المتوفرة على جهازك للمشاركة", "Your PS4 Shared Library (Push to All)");
    draw_text_clipped(F_LG, rtitle, ar ? (right_x + right_w - 30) : (right_x + 30), y0 + 24, right_w - 280, theme::TEXT_PRIMARY, ar ? 2 : 0);

    std::string mode_pill = lan_viewing_peer_
        ? tr("اضغط × للتثبيت المباشر", "Press X to Stream-Install")
        : tr("اضغط × للإرسال لكل الأجهزة", "Press X to Push to All");
    draw_pill(ar ? (right_x + 24) : (right_x + right_w - 246), y0 + 22, 222, 36, {18, 48, 32, 230}, theme::ACCENT_DIM, F_XS, mode_pill, theme::ACCENT_BRIGHT);

    const int list_y = y0 + 82;
    if (items.empty()) {
        draw_text(F_MD, lan_viewing_peer_
                  ? tr("لا توجد حزم مشاركة على هذا الجهاز", "No shared PKGs found on this peer")
                  : tr("لا توجد حزم محلية أو مهام مشاركة حالياً", "No local PKGs or active URLs to share yet"),
                  right_x + right_w / 2, list_y + 210, theme::TEXT_MUTED, 1);
        draw_text(F_XS, tr("أي لعبة محملة أو مثبّتة أو مرسلة في الطابور تظهر هنا تلقائياً",
                           "Downloaded, installed, or queued PKGs appear here automatically for LAN transfer"),
                  right_x + right_w / 2, list_y + 260, theme::TEXT_MUTED, 1);
        return;
    }

    if (lan_item_sel_ >= static_cast<int>(items.size())) lan_item_sel_ = static_cast<int>(items.size()) - 1;
    const int row_h = 104;
    const int row_gap = 12;
    const int visible = 5;

    for (int i = 0; i < visible; ++i) {
        int idx = lan_item_scroll_ + i;
        if (idx >= static_cast<int>(items.size())) break;
        const auto& it = items[idx];
        bool focused = (lan_focus_pane_ == 1 && idx == lan_item_sel_);
        int ry = list_y + i * (row_h + row_gap);

        draw_rounded_box(right_x + 24, ry, right_w - 48, row_h, 14, focused ? theme::SURFACE_HOVER : theme::SURFACE_ELEVATED);
        draw_rounded_border(right_x + 24, ry, right_w - 48, row_h, 14, focused ? theme::ACCENT : theme::BORDER_DIM, focused ? 2 : 1);

        draw_text_clipped(F_MD, it.title, ar ? (right_x + right_w - 44) : (right_x + 44), ry + 16, right_w - 280, theme::TEXT_PRIMARY, ar ? 2 : 0);
        std::string sz_str = it.size_bytes > 0 ? config::format_bytes(it.size_bytes) : it.pkg_type;
        draw_pill(ar ? (right_x + 42) : (right_x + right_w - 190), ry + 14, 148, 32, {10, 26, 18, 220}, theme::ACCENT_DIM, F_XS, sz_str, theme::ACCENT_BRIGHT);

        std::string meta = (it.title_id.empty() ? "PKG" : it.title_id) + "  •  " + it.pkg_type +
                           (it.is_local_file ? tr("  •  نقل مباشر عبر الشبكة المحلية", "  •  Direct LAN Transfer") : tr("  •  رابط مباشر", "  •  Direct URL"));
        draw_text_clipped(F_XS, meta, ar ? (right_x + right_w - 44) : (right_x + 44), ry + 58, right_w - 120, theme::TEXT_MUTED, ar ? 2 : 0);
    }
}

void AppUI::render_web_bridge_tab(uint32_t) {
    const int x0 = theme::SAFE_X;
    const int y0 = theme::CONTENT_TOP;
    const int w0 = theme::CONTENT_W;
    const int h0 = theme::CONTENT_H;

    // Split dashboard: Left QR Panel (540px) + Right Guide & Status Panel
    const int left_w = 540;
    const int gap = 28;
    const int right_x = x0 + left_w + gap;
    const int right_w = w0 - left_w - gap;

    // Left Card: Scannable QR Code + Direct URL
    draw_rounded_box(x0, y0, left_w, h0, 20, theme::SURFACE_BASE);
    draw_rounded_border(x0, y0, left_w, h0, 20, theme::ACCENT_DIM, 2);

    std::string bridge_url = "http://" + cached_ip_ + ":" + std::to_string(bridge_.port());

    draw_text(F_LG, tr("امسح الكود بجوالك", "Scan With Your Phone"), x0 + left_w / 2, y0 + 36, theme::TEXT_PRIMARY, 1);
    draw_text(F_XS, tr("يجب أن يكون الجوال والـ PS4 على نفس الشبكة", "Phone and PS4 must share the same Wi-Fi / LAN"),
              x0 + left_w / 2, y0 + 82, theme::TEXT_MUTED, 1);

    // Render crisp live QR Code
    try {
        using qrcodegen::QrCode;
        const QrCode qr = QrCode::encodeText(bridge_url.c_str(), QrCode::Ecc::MEDIUM);
        const int qr_sz = qr.getSize();
        const int card_sz = 340;
        const int qx = x0 + (left_w - card_sz) / 2;
        const int qy = y0 + 132;

        draw_rounded_box(qx, qy, card_sz, card_sz, 20, {244, 248, 246, 255});
        draw_rounded_border(qx, qy, card_sz, card_sz, 20, theme::ACCENT, 3);

        const int pad = 24;
        const int cell = (card_sz - pad * 2) / qr_sz;
        const int actual = cell * qr_sz;
        const int ox = qx + (card_sz - actual) / 2;
        const int oy = qy + (card_sz - actual) / 2;

        set_color(r_, {8, 12, 14, 255});
        for (int r = 0; r < qr_sz; ++r) {
            for (int c = 0; c < qr_sz; ++c) {
                if (qr.getModule(c, r)) {
                    SDL_Rect m{ox + c * cell, oy + r * cell, cell, cell};
                    SDL_RenderFillRect(r_, &m);
                }
            }
        }
    } catch (...) {}

    // URL pill below QR
    draw_pill(x0 + 44, y0 + 506, left_w - 88, 56, theme::SURFACE_ELEVATED, theme::ACCENT, F_MD, bridge_url, theme::ACCENT_BRIGHT);

    std::string srv_status = bridge_.is_running()
        ? tr("جسر الويب يعمل • جاهز لاستقبال الروابط", "Web Bridge Online • Ready for Links")
        : tr("جسر الويب متوقف", "Web Bridge Offline");
    draw_pill(x0 + 68, y0 + 586, left_w - 136, 40,
              bridge_.is_running() ? SDL_Color{16, 46, 30, 255} : theme::DANGER_BG,
              bridge_.is_running() ? theme::ACCENT_DIM : theme::DANGER,
              F_XS, srv_status, bridge_.is_running() ? theme::ACCENT : theme::DANGER);

    // Right Card: Step-by-Step Guide & Capabilities
    draw_rounded_box(right_x, y0, right_w, h0, 20, theme::SURFACE_BASE);
    draw_rounded_border(right_x, y0, right_w, h0, 20, theme::BORDER_SUBTLE, 1);

    bool ar = cfg_.is_arabic();
    int tx = ar ? (right_x + right_w - 40) : (right_x + 40);
    int align = ar ? 2 : 0;

    draw_text(F_XL, tr("إرسال روابط PKG ومصادر المتاجر بدون فلاش", "Send Direct PKG Links & Custom Stores"),
              tx, y0 + 38, theme::TEXT_PRIMARY, align);
    draw_text(F_SM, tr("بوابة ويب خفيفة تعمل مباشرة داخل جهاز PS4 دون الحاجة لتطبيق إضافي على الجوال.",
                       "Built-in LAN web dashboard running directly on PS4 — works from any mobile or PC browser."),
              tx, y0 + 96, theme::TEXT_MUTED, align);

    struct Step { const char* num; const char* t_ar; const char* t_en; const char* d_ar; const char* d_en; };
    const Step steps[3] = {
        { "1",
          "افتح الرابط أو امسح كود QR من متصفح جوالك",
          "Open the URL or scan the QR code on your phone",
          "تظهر لك لوحة تحكم بنفس تصميم Matte Grain لإرسال الروابط ومراقبة التحميل.",
          "Opens a matching Matte Grain mobile web dashboard right from your PS4." },
        { "2",
          "ألصق رابط ملف .pkg مباشر أو أضف رابط متجر JSON خاص بك",
          "Paste any direct .pkg URL or add your own JSON Store Catalog",
          "يدعم إضافة الترويسات المخصصة (Cookie / Referer) ومصادر الكتالوج الخاصة بك.",
          "Supports optional custom HTTP headers (Cookie/Referer) and custom JSON store feeds." },
        { "3",
          "الـ PS4 يحمّل ويثبّت في نفس الوقت بدون ضعف المساحة",
          "PS4 downloads & installs simultaneously with 1x storage",
          "التثبيت يتم مباشرة أثناء التحميل عبر BGFT بدون حفظ ملف مؤقت مكرر على الهارد!",
          "Installs on the fly via native BGFT with zero temporary duplicate PKG on HDD!" }
    };

    int sy = y0 + 168;
    for (int i = 0; i < 3; ++i) {
        draw_rounded_box(right_x + 34, sy, right_w - 68, 126, 16, theme::SURFACE_ELEVATED);
        draw_rounded_border(right_x + 34, sy, right_w - 68, 126, 16, theme::BORDER_DIM, 1);

        int badge_cx = ar ? (right_x + right_w - 76) : (right_x + 76);
        draw_filled_circle(badge_cx, sy + 63, 24, theme::ACCENT);
        draw_text(F_MD, steps[i].num, badge_cx, sy + 49, theme::TEXT_ON_ACCENT, 1);

        int stx = ar ? (right_x + right_w - 120) : (right_x + 120);
        draw_text(F_MD, tr(steps[i].t_ar, steps[i].t_en), stx, sy + 24, theme::TEXT_PRIMARY, align);
        draw_text(F_XS, tr(steps[i].d_ar, steps[i].d_en), stx, sy + 68, theme::TEXT_MUTED, align);
        sy += 146;
    }

    // Bottom status bar inside right card
    std::string req_info = tr("الطلبات المستلمة في هذه الجلسة: ", "Requests served this session: ") +
                           std::to_string(bridge_.requests_served());
    draw_text(F_XS, req_info, tx, y0 + h0 - 48, theme::ACCENT, align);
}

void AppUI::render_settings_tab(uint32_t) {
    const int x0 = theme::SAFE_X;
    const int y0 = theme::CONTENT_TOP;
    const int w0 = theme::CONTENT_W;
    const int h0 = theme::CONTENT_H;

    const int left_w = 1080;
    const int gap = 26;
    const int right_x = x0 + left_w + gap;
    const int right_w = w0 - left_w - gap;

    bool ar = cfg_.is_arabic();

    // Left: Interactive Settings Rows
    struct SettingRow {
        std::string label;
        std::string value;
        bool is_on;
        bool is_toggle;
    };

    UpdateInfo uinfo = updater_.snapshot();
    std::string upd_val;
    bool upd_highlight = false;
    if (uinfo.checking) {
        upd_val = tr("جاري الفحص...", "Checking...");
    } else if (uinfo.update_available) {
        upd_val = tr("تثبيت ", "Install ") + uinfo.latest_version;
        upd_highlight = true;
    } else if (uinfo.checked && uinfo.error.empty()) {
        upd_val = tr("محدّث (v", "Up to date (v") + std::string(APP_VERSION_STR) + ")";
    } else {
        upd_val = tr("فحص التحديثات", "Check Update");
        upd_highlight = true;
    }

    std::string dl_dir_display;
    {
        std::lock_guard<std::mutex> clk(config::mutex());
        dl_dir_display = cfg_.download_dir;
    }

    std::vector<SettingRow> rows = {
        { tr("تحديث التطبيق من GitHub (Check Update)", "Check App Update (GitHub)"),
          upd_val, upd_highlight, true },
        { tr("لغة الواجهة", "Interface Language"),
          cfg_.is_arabic() ? "العربية (Arabic)" : "English (الإنجليزية)", true, false },
        { tr("مصدر المعرض النشط", "Active Store Catalog"),
          cfg_.active_source_name(), true, false },
        { tr("مسار الحفظ الاحتياطي (عند إيقاف البث)", "Fallback Storage Path (Legacy Mode)"),
          dl_dir_display, true, false },
        { tr("التثبيت المباشر أثناء التحميل (بدون ضعف المساحة)", "Direct Stream-Install (1x Space)"),
          cfg_.stream_install ? tr("مفعّل", "ON") : tr("معطّل", "OFF"), cfg_.stream_install, true },
        { tr("بث HTTPS مباشر لـ BGFT (أغلق التطبيق لأقصى سرعة)", "Direct HTTPS BGFT (Close App = MAX Speed)"),
          cfg_.direct_https_bgft ? tr("مفعّل", "ON") : tr("بروكسي الرام", "RAM Proxy"), cfg_.direct_https_bgft, true },
        { tr("حذف ملف PKG بعد التثبيت (الوضع التقليدي)", "Auto-Delete PKG (Legacy Mode)"),
          cfg_.stream_install
              ? tr("بث مباشر", "1x Stream")
              : (cfg_.auto_delete_after_install ? tr("مفعّل", "ON") : tr("معطّل", "OFF")),
          cfg_.stream_install || cfg_.auto_delete_after_install, true },
        { tr("استئناف المهام تلقائياً بعد التشغيل", "Auto-Resume Tasks On Boot"),
          cfg_.auto_resume_on_boot ? tr("مفعّل", "ON") : tr("معطّل", "OFF"), cfg_.auto_resume_on_boot, true }
    };

    const int row_h = 80;
    const int row_gap = 12;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        int ry = y0 + i * (row_h + row_gap);
        bool focused = (i == settings_sel_);

        if (focused) {
            draw_rounded_box(x0 - 3, ry - 3, left_w + 6, row_h + 6, 18, theme::ACCENT_GLOW);
        }
        draw_rounded_box(x0, ry, left_w, row_h, 16, focused ? theme::SURFACE_HOVER : theme::SURFACE_BASE);
        draw_rounded_border(x0, ry, left_w, row_h, 16, focused ? theme::ACCENT : theme::BORDER_DIM, focused ? 2 : 1);

        draw_text(F_MD, rows[i].label, ar ? (x0 + left_w - 28) : (x0 + 28), ry + 24, theme::TEXT_PRIMARY, ar ? 2 : 0);

        int pill_w = (i == 0) ? 240 : (rows[i].is_toggle ? 168 : 380);
        int pill_x = ar ? (x0 + 24) : (x0 + left_w - pill_w - 24);
        SDL_Color pbg = rows[i].is_toggle
            ? (rows[i].is_on ? SDL_Color{18, 52, 34, 255} : theme::SURFACE_ELEVATED)
            : theme::SURFACE_ELEVATED;
        SDL_Color pfg = rows[i].is_toggle
            ? (rows[i].is_on ? theme::ACCENT_BRIGHT : theme::TEXT_MUTED)
            : theme::ACCENT_BRIGHT;
        SDL_Color pbd = (rows[i].is_toggle && rows[i].is_on) ? theme::ACCENT : theme::BORDER_SUBTLE;
        if (i == 0 && uinfo.update_available) {
            pbg = theme::ACCENT;
            pfg = theme::TEXT_ON_ACCENT;
            pbd = theme::ACCENT_BRIGHT;
        }

        draw_pill(pill_x, ry + 18, pill_w, 44, pbg, pbd, F_XS, truncate_utf8(rows[i].value, 36), pfg);
    }

    // Right Top Card: Storage Gauge
    const int st_h = 240;
    draw_rounded_box(right_x, y0, right_w, st_h, 20, theme::SURFACE_BASE);
    draw_rounded_border(right_x, y0, right_w, st_h, 20, theme::BORDER_SUBTLE, 1);

    int rtx = ar ? (right_x + right_w - 30) : (right_x + 30);
    int ralign = ar ? 2 : 0;
    draw_text(F_LG, tr("مساحة التخزين", "Console Storage"), rtx, y0 + 28, theme::TEXT_PRIMARY, ralign);

    float used_ratio = 0.0f;
    if (cached_total_bytes_ > 0 && cached_total_bytes_ >= cached_free_bytes_) {
        used_ratio = static_cast<float>(cached_total_bytes_ - cached_free_bytes_) / static_cast<float>(cached_total_bytes_);
    }
    draw_rounded_box(right_x + 30, y0 + 96, right_w - 60, 18, 9, theme::BG_OBSIDIAN);
    draw_rounded_box(right_x + 30, y0 + 96, std::max(18, static_cast<int>((right_w - 60) * used_ratio)), 18, 9, theme::ACCENT);

    std::string sp_free = tr("المتاح: ", "Free: ") + config::format_bytes(cached_free_bytes_);
    std::string sp_tot  = tr("الإجمالي: ", "Total: ") + config::format_bytes(cached_total_bytes_);
    draw_text(F_SM, sp_free, rtx, y0 + 136, theme::ACCENT_BRIGHT, ralign);
    draw_text(F_XS, sp_tot,  rtx, y0 + 178, theme::TEXT_MUTED, ralign);

    // Right Bottom Card: Disclaimer & App Info
    const int disc_y = y0 + st_h + 24;
    const int disc_h = h0 - st_h - 24;
    draw_rounded_box(right_x, disc_y, right_w, disc_h, 20, theme::SURFACE_BASE);
    draw_rounded_border(right_x, disc_y, right_w, disc_h, 20, theme::BORDER_SUBTLE, 1);

    draw_text(F_LG, tr("إخلاء المسؤولية", "Disclaimer"), rtx, disc_y + 28, theme::WARNING, ralign);

    if (ar) {
        draw_text(F_SM, "نحن غير مسؤولين عن روابط التحميل أو محتوى المصادر", rtx, disc_y + 84, theme::TEXT_SECONDARY, 2);
        draw_text(F_SM, "الخارجية المضافة من قبل المستخدم.", rtx, disc_y + 120, theme::TEXT_SECONDARY, 2);
        draw_text(F_SM, "هذا التطبيق أداة تثبيت مباشر لحزم PKG أثناء التحميل", rtx, disc_y + 168, theme::TEXT_MUTED, 2);
        draw_text(F_SM, "عبر نظام BGFT الأصلي ليكون أسرع ولا يحتاج ضعف", rtx, disc_y + 204, theme::TEXT_MUTED, 2);
        draw_text(F_SM, "المساحة التخزينية على جهاز PS4.", rtx, disc_y + 240, theme::TEXT_MUTED, 2);
    } else {
        draw_text(F_SM, "We are not responsible for external download URLs", rtx, disc_y + 84, theme::TEXT_SECONDARY, 0);
        draw_text(F_SM, "or third-party catalog sources added by the user.", rtx, disc_y + 120, theme::TEXT_SECONDARY, 0);
        draw_text(F_SM, "Streams & installs PS4 PKG files on the fly via", rtx, disc_y + 168, theme::TEXT_MUTED, 0);
        draw_text(F_SM, "native BGFT for faster speed and 1x HDD space.", rtx, disc_y + 204, theme::TEXT_MUTED, 0);
    }

    draw_text(F_XS, std::string("PS4 PKG Store v") + APP_VERSION_STR + "  •  BGFT Direct Stream-Install", rtx, disc_y + disc_h - 46, theme::ACCENT, ralign);
}

void AppUI::render_detail_modal(uint32_t) {
    // Dim backdrop
    set_color(r_, {4, 6, 8, 195});
    SDL_Rect full{0, 0, theme::SCREEN_W, theme::SCREEN_H};
    SDL_RenderFillRect(r_, &full);

    const int mw = 960;
    const int mh = 520;
    const int mx = (theme::SCREEN_W - mw) / 2;
    const int my = (theme::SCREEN_H - mh) / 2;

    draw_rounded_box(mx - 4, my - 4, mw + 8, mh + 8, 26, theme::ACCENT_GLOW);
    draw_rounded_box(mx, my, mw, mh, 22, theme::SURFACE_BASE);
    draw_rounded_border(mx, my, mw, mh, 22, theme::ACCENT, 2);

    bool ar = cfg_.is_arabic();
    int tx = ar ? (mx + mw - 42) : (mx + 42);
    int align = ar ? 2 : 0;

    // Header band
    draw_rounded_box(mx + 14, my + 14, mw - 28, 130, 16, category_tint(modal_item_.category));
    draw_text_clipped(F_XL, modal_item_.display_title(ar), tx, my + 34, mw - 120, theme::TEXT_PRIMARY, align);

    std::string meta = modal_item_.title_id + "   •   " + modal_item_.version + "   •   " +
                       modal_item_.size_label + "   •   " + modal_item_.author;
    draw_text(F_SM, meta, tx, my + 92, theme::ACCENT_BRIGHT, align);

    // Description
    draw_text(F_MD, tr("الوصف", "Description"), tx, my + 174, theme::TEXT_PRIMARY, align);
    draw_text_clipped(F_SM, modal_item_.display_desc(ar), tx, my + 216, mw - 84, theme::TEXT_SECONDARY, align);

    // Source URL preview box
    draw_rounded_box(mx + 38, my + 286, mw - 76, 62, 12, theme::BG_OBSIDIAN);
    draw_rounded_border(mx + 38, my + 286, mw - 76, 62, 12, theme::BORDER_DIM, 1);
    draw_text_clipped(F_XS, modal_item_.pkg_url, mx + 56, my + 306, mw - 112, theme::TEXT_MUTED, 0);

    // Stream-install note
    std::string note = cfg_.stream_install
        ? tr("يتم التحميل والتثبيت مباشرة في نفس الوقت عبر BGFT بدون ملف مؤقت أو مضاعفة المساحة!",
             "Streams & installs simultaneously via PS4 BGFT — faster with zero duplicate storage!")
        : tr("سيتم تحميل ملف PKG مع دعم الاستئناف الكامل ثم تثبيته مباشرة على الجهاز.",
             "Downloads with full HTTP Range resume support, then installs directly onto your PS4.");
    draw_text(F_XS, note, mx + mw / 2, my + 374, theme::ACCENT, 1);

    // Action Buttons
    const int btn_y = my + mh - 92;
    draw_pill(mx + 44, btn_y, 286, 56, theme::ACCENT, theme::ACCENT_BRIGHT, F_MD,
              tr("[X]  تثبيت مباشر الآن", "[X]  Stream-Install"), theme::TEXT_ON_ACCENT);
    draw_pill(mx + 348, btn_y, 310, 56, {18, 46, 32, 240}, theme::ACCENT, F_MD,
              tr("[□]  إرسال لكل الأجهزة", "[□]  Push All PS4s"), theme::ACCENT_BRIGHT);
    draw_pill(mx + 676, btn_y, 240, 56, theme::SURFACE_ELEVATED, theme::BORDER_SUBTLE, F_MD,
              tr("[O]  رجوع", "[O]  Back"), theme::TEXT_SECONDARY);
}

void AppUI::render_toast(uint32_t now_ms) {
    if (toast_msg_.empty() || now_ms > toast_until_ms_) return;
    TextEntry e = get_text(F_SM, toast_msg_, theme::TEXT_PRIMARY);
    int tw = std::min(880, e.w + 64);
    int th = 52;
    int tx = theme::SCREEN_W - theme::SAFE_X - tw;
    int ty = theme::SCREEN_H - theme::SAFE_Y - theme::BOTTOM_BAR_H - th - 16;

    draw_rounded_box(tx, ty, tw, th, 14, {14, 34, 24, 245});
    draw_rounded_border(tx, ty, tw, th, 14, theme::ACCENT, 2);
    draw_text_clipped(F_SM, toast_msg_, tx + tw / 2, ty + 12, tw - 32, theme::TEXT_PRIMARY, 1);
}
