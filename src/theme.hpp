#pragma once

#include <SDL2/SDL.h>
#include <cstdint>

namespace theme {

// Screen resolution (standard PS4 1080p TV canvas)
constexpr int SCREEN_W = 1920;
constexpr int SCREEN_H = 1080;

// TV overscan safe margins (comfortable couch viewing)
constexpr int SAFE_X = 56;
constexpr int SAFE_Y = 34;
constexpr int TOP_BAR_H = 82;
constexpr int BOTTOM_BAR_H = 54;
constexpr int CONTENT_TOP = SAFE_Y + TOP_BAR_H + 22;
constexpr int CONTENT_BOTTOM = SCREEN_H - SAFE_Y - BOTTOM_BAR_H - 18;
constexpr int CONTENT_H = CONTENT_BOTTOM - CONTENT_TOP;
constexpr int CONTENT_W = SCREEN_W - (SAFE_X * 2);

// Exact PSPKG Matte Grain Color Palette
constexpr SDL_Color BG_OBSIDIAN       = { 8,   10,  12,  255 }; // #080A0C
constexpr SDL_Color SURFACE_BASE      = { 16,  23,  26,  255 }; // #10171A
constexpr SDL_Color SURFACE_ELEVATED  = { 22,  29,  32,  255 }; // #161D20
constexpr SDL_Color SURFACE_HOVER     = { 27,  38,  42,  255 }; // #1B262A
constexpr SDL_Color SURFACE_GLASS     = { 16,  23,  26,  235 }; // semi-opaque matte panel
constexpr SDL_Color BORDER_SUBTLE     = { 38,  52,  58,  255 }; // #26343A
constexpr SDL_Color BORDER_DIM        = { 28,  38,  43,  255 }; // #1C262B

// Primary Emerald Dragon Green Accent
constexpr SDL_Color ACCENT            = { 46,  204, 113, 255 }; // #2ECC71
constexpr SDL_Color ACCENT_BRIGHT     = { 72,  228, 137, 255 }; // #48E489
constexpr SDL_Color ACCENT_DIM        = { 26,  112, 64,  255 }; // #1A7040
constexpr SDL_Color ACCENT_GLOW       = { 46,  204, 113, 38  }; // subtle emerald tint

// Status Colors
constexpr SDL_Color DANGER            = { 255, 90,  95,  255 }; // #FF5A5F
constexpr SDL_Color DANGER_BG         = { 68,  24,  28,  255 }; // #44181C
constexpr SDL_Color WARNING           = { 245, 166, 35,  255 }; // #F5A623
constexpr SDL_Color WARNING_BG        = { 64,  45,  16,  255 }; // #402D10
constexpr SDL_Color INFO              = { 56,  182, 255, 255 }; // #38B6FF
constexpr SDL_Color INFO_BG           = { 18,  48,  66,  255 }; // #123042

// Typography Colors
constexpr SDL_Color TEXT_PRIMARY      = { 236, 247, 240, 255 }; // #ECF7F0
constexpr SDL_Color TEXT_SECONDARY    = { 186, 204, 206, 255 }; // #BACCDE
constexpr SDL_Color TEXT_MUTED        = { 126, 146, 154, 255 }; // #7E929A
constexpr SDL_Color TEXT_ON_ACCENT    = { 8,   12,  10,  255 }; // dark ink on emerald

// PlayStation Button Pill Accent Colors
constexpr SDL_Color BTN_CROSS         = { 104, 168, 255, 255 };
constexpr SDL_Color BTN_CIRCLE        = { 255, 102, 102, 255 };
constexpr SDL_Color BTN_SQUARE        = { 226, 128, 214, 255 };
constexpr SDL_Color BTN_TRIANGLE      = { 46,  204, 113, 255 };

// Balanced Console Font Sizes (for 1080p TV couch viewing)
constexpr int FONT_XS    = 19;
constexpr int FONT_SM    = 22;
constexpr int FONT_MD    = 26;
constexpr int FONT_LG    = 31;
constexpr int FONT_XL    = 38;
constexpr int FONT_TITLE = 44;

} // namespace theme
