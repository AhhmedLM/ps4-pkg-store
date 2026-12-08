#pragma once

#include "catalog.hpp"
#include "config.hpp"
#include "downloader.hpp"
#include "input.hpp"
#include "lan_share.hpp"
#include "updater.hpp"
#include "web_bridge.hpp"

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

enum class AppTab {
    Store = 0,
    Downloads = 1,
    Lan = 2,
    WebBridge = 3,
    Settings = 4,
    Count = 5
};

class AppUI {
public:
    AppUI(AppConfig& cfg, CatalogManager& catalog, DownloadManager& dl, WebBridgeServer& bridge, LanShareManager& lan);
    ~AppUI();

    // Preloads bundled .ttf font files into RAM before libjbc escapes the /app0 sandbox root.
    static bool preload_fonts_into_ram(const std::string& assets_dir);

    bool init(SDL_Renderer* renderer, const std::string& assets_dir);
    void shutdown();

    void handle_input(InputAction act, uint32_t now_ms);
    void render(uint32_t now_ms);

    // Useful for headless visual verification / automated screenshots
    void set_tab(AppTab tab);
    void open_first_modal_for_preview();
    void show_toast(const std::string& msg, uint32_t now_ms);

private:
    struct TextEntry {
        SDL_Texture* tex = nullptr;
        int w = 0;
        int h = 0;
        uint64_t last_used_frame = 0;
    };

    enum FontSlot {
        F_XS = 0,
        F_SM = 1,
        F_MD = 2,
        F_LG = 3,
        F_XL = 4,
        F_TITLE = 5,
        F_COUNT = 6
    };

    void create_matte_grain_bg();
    void clear_text_cache();
    void prune_text_cache();
    TextEntry get_text(FontSlot slot, const std::string& utf8, SDL_Color col);
    void draw_text(FontSlot slot, const std::string& utf8, int x, int y, SDL_Color col, int align = 0); // 0=left, 1=center, 2=right
    void draw_text_clipped(FontSlot slot, const std::string& utf8, int x, int y, int max_w, SDL_Color col, int align = 0);

    // Primitives
    void draw_filled_circle(int cx, int cy, int radius, SDL_Color col);
    void draw_rounded_box(int x, int y, int w, int h, int radius, SDL_Color fill);
    void draw_rounded_border(int x, int y, int w, int h, int radius, SDL_Color border, int thickness = 2);
    void draw_pill(int x, int y, int w, int h, SDL_Color bg, SDL_Color border, FontSlot slot, const std::string& label, SDL_Color fg);
    void draw_ps_button(int cx, int cy, int r, SDL_Color ring_col, const std::string& sym);
    void draw_cube_logo(int cx, int cy, int radius);

    // Sections
    void render_top_bar(uint32_t now_ms);
    void render_bottom_bar();
    void render_store_tab(uint32_t now_ms);
    void render_downloads_tab(uint32_t now_ms);
    void render_lan_tab(uint32_t now_ms);
    void render_web_bridge_tab(uint32_t now_ms);
    void render_settings_tab(uint32_t now_ms);
    void render_detail_modal(uint32_t now_ms);
    void render_toast(uint32_t now_ms);

    // Helpers
    std::vector<CatalogItem> filtered_catalog() const;
    std::string tr(const char* ar, const char* en) const;
    std::string localize_category(const std::string& cat) const;

    AppConfig& cfg_;
    CatalogManager& catalog_;
    DownloadManager& dl_;
    WebBridgeServer& bridge_;
    LanShareManager& lan_;
    AppUpdater updater_{APP_VERSION_STR};
    bool update_toast_shown_ = false;
    bool lan_scanned_once_ = false;

    SDL_Renderer* r_ = nullptr;
    SDL_Texture* bg_tex_ = nullptr;
    TTF_Font* fonts_[F_COUNT] = {};
    std::unordered_map<std::string, TextEntry> text_cache_;
    uint64_t frame_counter_ = 0;

    // UI State
    AppTab tab_ = AppTab::Store;
    int category_idx_ = 0;
    int store_sel_ = 0;
    int store_scroll_row_ = 0;
    bool modal_open_ = false;
    CatalogItem modal_item_;

    int dl_sel_ = 0;
    int dl_scroll_ = 0;

    int lan_peer_sel_ = 0;
    int lan_item_sel_ = 0;
    int lan_item_scroll_ = 0;
    int lan_focus_pane_ = 0; // 0 = peers list, 1 = library items
    std::string lan_active_peer_ip_;
    int lan_active_peer_port_ = 8080;
    std::vector<LanLibraryItem> lan_peer_items_;
    bool lan_viewing_peer_ = false;

    int settings_sel_ = 0;

    // Toast overlay
    std::string toast_msg_;
    uint32_t toast_until_ms_ = 0;

    // Cached disk stats (refreshed periodically)
    uint64_t cached_free_bytes_ = 0;
    uint64_t cached_total_bytes_ = 0;
    uint32_t last_disk_check_ms_ = 0;
    std::string cached_ip_;
};
