#include "catalog.hpp"
#include "config.hpp"
#include "downloader.hpp"
#include "input.hpp"
#include "lan_share.hpp"
#include "pkg_installer.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include "web_bridge.hpp"

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <curl/curl.h>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(__PS4__) || defined(__ORBIS__)
#include <orbis/SystemService.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

extern "C" {
// Give PS4 libc a generous 512 MB dynamic heap so SDL2 + Piglet + libcurl/mbedTLS +
// libarchive/liblzma (7z/RAR5 dictionaries) NEVER hit OOM and terminate the app!
size_t sceLibcHeapSize = 512 * 1024 * 1024;
unsigned int sceLibcHeapExtendedAlloc = 1;
}
#endif

namespace {

#if defined(__PS4__) || defined(__ORBIS__)
[[noreturn]] void ps4_shell_exit() {
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    pkg_installer::shutdown();
    sceSystemServiceLoadExec("exit", nullptr);
    for (;;) {
        sceKernelUsleep(1000000);
    }
}
#endif

#if !defined(__PS4__) && !defined(__ORBIS__)
void save_renderer_bmp(SDL_Renderer* r, const std::string& path) {
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormat(0, theme::SCREEN_W, theme::SCREEN_H, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return;
    if (SDL_RenderReadPixels(r, nullptr, SDL_PIXELFORMAT_ARGB8888, surf->pixels, surf->pitch) == 0) {
        SDL_SaveBMP(surf, path.c_str());
    }
    SDL_FreeSurface(surf);
}
#endif

} // namespace

int main(int argc, char* argv[]) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(SIGPIPE)
    std::signal(SIGPIPE, SIG_IGN);
#endif

#if defined(__PS4__) || defined(__ORBIS__)
    // 1. Pre-load UI/input sysmodules before SDL2 so zero NIDs can ever be unresolved
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_PAD);
    sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT);
#endif

    // 2. Preload /app0/assets/fonts/Tajawal-*.ttf into RAM BEFORE libjbc changes filesystem root!
    std::string initial_assets_dir = config::resolve_assets_dir();
    AppUI::preload_fonts_into_ram(initial_assets_dir);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
#if defined(__PS4__) || defined(__ORBIS__)
        ps4_shell_exit();
#else
        return 1;
#endif
    }

    if (TTF_Init() != 0) {
        std::fprintf(stderr, "TTF_Init failed: %s\n", TTF_GetError());
        SDL_Quit();
#if defined(__PS4__) || defined(__ORBIS__)
        ps4_shell_exit();
#else
        return 1;
#endif
    }

    // 3. Escape PS4 /mnt/sandbox via libjbc (sets prison0 + rootvnode + elevated sceProcType/sonyCred)
    //    and initialize Net, NetPool, AppInstUtil, and BGFT with elevated homebrew credentials!
    pkg_installer::jailbreak_init();
    pkg_installer::init();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::string preview_dir;
#if !defined(__PS4__) && !defined(__ORBIS__)
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--preview-screenshots") == 0) {
            preview_dir = argv[i + 1];
        }
    }
#endif

    Uint32 win_flags = SDL_WINDOW_SHOWN;
#if defined(__PS4__) || defined(__ORBIS__)
    win_flags |= SDL_WINDOW_FULLSCREEN;
#endif

    SDL_Window* window = SDL_CreateWindow(
        "PS4 PKG Store",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        theme::SCREEN_W,
        theme::SCREEN_H,
        win_flags
    );
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        TTF_Quit();
        SDL_Quit();
#if defined(__PS4__) || defined(__ORBIS__)
        ps4_shell_exit();
#else
        return 1;
#endif
    }

    SDL_Renderer* renderer = SDL_CreateRenderer(
        window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC
    );
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!renderer) {
        std::fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        TTF_Quit();
        SDL_Quit();
#if defined(__PS4__) || defined(__ORBIS__)
        ps4_shell_exit();
#else
        return 1;
#endif
    }

    SDL_RenderSetLogicalSize(renderer, theme::SCREEN_W, theme::SCREEN_H);
    SDL_SetRenderDrawColor(renderer, theme::BG_OBSIDIAN.r, theme::BG_OBSIDIAN.g, theme::BG_OBSIDIAN.b, 255);
    SDL_RenderClear(renderer);
    SDL_RenderPresent(renderer);

    // 4. Load config on real /data/ps4_pkg_store, start DownloadManager, StreamProxy, LAN share & Web Bridge
    AppConfig cfg = config::load();
    CatalogManager catalog(cfg.data_dir);
    DownloadManager dl(cfg);
    LanShareManager lan(cfg, dl);
    WebBridgeServer bridge(cfg, dl, catalog, lan);

    dl.start();
    lan.start(8082);
    bridge.start(cfg.web_bridge_port);
    catalog.fetch_async(cfg.active_source_url(), cfg.active_source_name());

    AppUI ui(cfg, catalog, dl, bridge, lan);
    if (!ui.init(renderer, initial_assets_dir)) {
        std::fprintf(stderr, "UI init failed (check assets/fonts/Tajawal-*.ttf)\n");
        bridge.stop();
        lan.stop();
        dl.stop();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        TTF_Quit();
        SDL_Quit();
#if defined(__PS4__) || defined(__ORBIS__)
        ps4_shell_exit();
#else
        return 1;
#endif
    }

#if !defined(__PS4__) && !defined(__ORBIS__)
    if (!preview_dir.empty()) {
        config::ensure_dir(preview_dir);
        uint32_t t = SDL_GetTicks();

        // 1. Store tab (Arabic Matte Grain)
        ui.set_tab(AppTab::Store);
        ui.render(t);
        SDL_RenderPresent(renderer);
        save_renderer_bmp(renderer, preview_dir + "/01_store.bmp");

        // 2. Package Details Modal
        ui.open_first_modal_for_preview();
        ui.render(t);
        SDL_RenderPresent(renderer);
        save_renderer_bmp(renderer, preview_dir + "/02_modal.bmp");

        // 3. Downloads tab (with sample paused & active items if empty)
        ui.set_tab(AppTab::Downloads);
        if (dl.tasks_snapshot().empty()) {
            std::string id1 = dl.enqueue("أبولو لإدارة التخزينات (Apollo Save Tool)", "http://127.0.0.1:1/apollo.pkg", "APOL00004", 47185920ULL);
            dl.pause_task(id1);
            std::string id2 = dl.enqueue("مدير الألعاب Itemzflow Game Manager", "http://127.0.0.1:1/itemzflow.pkg", "ITEM00001", 100663296ULL);
            dl.pause_task(id2);
        }
        ui.show_toast("تم استئناف التحميلات تلقائياً من آخر بايت", t);
        ui.render(t);
        SDL_RenderPresent(renderer);
        save_renderer_bmp(renderer, preview_dir + "/03_downloads.bmp");

        // 4. LAN Multi-PS4 Share tab
        ui.set_tab(AppTab::Lan);
        ui.render(t);
        SDL_RenderPresent(renderer);
        save_renderer_bmp(renderer, preview_dir + "/04_lan.bmp");

        // 5. Web Bridge + Live QR tab
        ui.set_tab(AppTab::WebBridge);
        ui.render(t);
        SDL_RenderPresent(renderer);
        save_renderer_bmp(renderer, preview_dir + "/05_web_bridge.bmp");

        // 6. Settings + Disclaimer tab
        ui.set_tab(AppTab::Settings);
        ui.render(t);
        SDL_RenderPresent(renderer);
        save_renderer_bmp(renderer, preview_dir + "/06_settings.bmp");

        ui.shutdown();
        bridge.stop();
        lan.stop();
        dl.stop();
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        TTF_Quit();
        SDL_Quit();
        pkg_installer::shutdown();
        curl_global_cleanup();
        return 0;
    }
#endif

    InputManager input;
    input.init();

    bool running = true;
    uint32_t last_input_ms = SDL_GetTicks();
    uint32_t last_render_ms = 0;
    while (running) {
        uint32_t now_ms = SDL_GetTicks();
        InputAction act = input.poll(now_ms);
        if (act == InputAction::Quit) {
            running = false;
            break;
        }
        bool had_input = (act != InputAction::None);
        if (had_input) {
            last_input_ms = now_ms;
            ui.handle_input(act, now_ms);
        }

        // During active downloads, drop idle rendering from 60 FPS -> ~4 FPS after 4s of inactivity
        // to free PS4 Jaguar CPU/GPU & memory bus bandwidth for StreamProxy TLS + BGFT!
        bool idle_download = !had_input && dl.has_active_download() && (now_ms - last_input_ms > 4000);
        if (!idle_download || last_render_ms == 0 || (now_ms - last_render_ms >= 250)) {
            ui.render(now_ms);
            SDL_RenderPresent(renderer);
            last_render_ms = now_ms;
        }
        SDL_Delay(16);
    }

    input.shutdown();
    ui.shutdown();
    catalog.stop();
    bridge.stop();
    lan.stop();
    dl.stop();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    TTF_Quit();
    SDL_Quit();
    curl_global_cleanup();
#if defined(__PS4__) || defined(__ORBIS__)
    ps4_shell_exit();
#else
    pkg_installer::shutdown();
    return 0;
#endif
}
