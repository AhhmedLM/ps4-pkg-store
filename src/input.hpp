#pragma once

#include <SDL2/SDL.h>
#include <cstdint>

enum class InputAction {
    None,
    Up,
    Down,
    Left,
    Right,
    Cross,    // Confirm / Select / Download / Pause-Resume
    Circle,   // Back / Close modal
    Square,   // Delete / Cancel
    Triangle, // Refresh / Retry
    L1,       // Previous top tab
    R1,       // Next top tab
    L2,       // Previous category / option
    R2,       // Next category / option
    Options,  // Global action (Pause/Resume All)
    Quit
};

class InputManager {
public:
    InputManager();
    ~InputManager();

    void init();
    void shutdown();

    // Polls SDL events and returns the next discrete console action (with analog/dpad repeat).
    InputAction poll(uint32_t now_ms);

private:
    SDL_GameController* controller_ = nullptr;
    SDL_Joystick* joystick_ = nullptr;
    bool using_gc_ = false;

    // Directional repeat state
    InputAction held_dir_ = InputAction::None;
    uint32_t dir_press_ms_ = 0;
    uint32_t dir_last_repeat_ms_ = 0;

    // Trigger edge detection
    bool l2_down_ = false;
    bool r2_down_ = false;
};
