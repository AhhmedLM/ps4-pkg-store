#include "input.hpp"

#include <cstdlib>

namespace {
constexpr int16_t STICK_DEADZONE = 16000;
constexpr int16_t TRIGGER_THRESHOLD = 16000;
constexpr uint32_t REPEAT_DELAY_MS = 320;
constexpr uint32_t REPEAT_RATE_MS = 115;
} // namespace

InputManager::InputManager() = default;

InputManager::~InputManager() {
    shutdown();
}

void InputManager::init() {
    int count = SDL_NumJoysticks();
    for (int i = 0; i < count; ++i) {
        if (SDL_IsGameController(i)) {
            controller_ = SDL_GameControllerOpen(i);
            if (controller_) {
                using_gc_ = true;
                break;
            }
        }
    }
    if (!controller_ && count > 0) {
        joystick_ = SDL_JoystickOpen(0);
        using_gc_ = false;
    }
}

void InputManager::shutdown() {
    if (controller_) {
        SDL_GameControllerClose(controller_);
        controller_ = nullptr;
    }
    if (joystick_) {
        SDL_JoystickClose(joystick_);
        joystick_ = nullptr;
    }
    using_gc_ = false;
}

InputAction InputManager::poll(uint32_t now_ms) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
            case SDL_QUIT:
                return InputAction::Quit;

            case SDL_CONTROLLERDEVICEADDED:
                if (!controller_) init();
                break;

            case SDL_CONTROLLERDEVICEREMOVED:
                shutdown();
                init();
                break;

            case SDL_CONTROLLERBUTTONDOWN: {
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_A:             return InputAction::Cross;
                    case SDL_CONTROLLER_BUTTON_B:             return InputAction::Circle;
                    case SDL_CONTROLLER_BUTTON_X:             return InputAction::Square;
                    case SDL_CONTROLLER_BUTTON_Y:             return InputAction::Triangle;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:  return InputAction::L1;
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return InputAction::R1;
                    case SDL_CONTROLLER_BUTTON_START:         return InputAction::Options;
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                        held_dir_ = InputAction::Up; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Up;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                        held_dir_ = InputAction::Down; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Down;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                        held_dir_ = InputAction::Left; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Left;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                        held_dir_ = InputAction::Right; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Right;
                    default: break;
                }
                break;
            }

            case SDL_CONTROLLERBUTTONUP: {
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP:
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                        held_dir_ = InputAction::None;
                        break;
                    default: break;
                }
                break;
            }

            case SDL_CONTROLLERAXISMOTION: {
                if (ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT) {
                    bool down = ev.caxis.value > TRIGGER_THRESHOLD;
                    if (down && !l2_down_) { l2_down_ = true; return InputAction::L2; }
                    if (!down) l2_down_ = false;
                } else if (ev.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
                    bool down = ev.caxis.value > TRIGGER_THRESHOLD;
                    if (down && !r2_down_) { r2_down_ = true; return InputAction::R2; }
                    if (!down) r2_down_ = false;
                } else if (ev.caxis.axis == SDL_CONTROLLER_AXIS_LEFTX || ev.caxis.axis == SDL_CONTROLLER_AXIS_LEFTY) {
                    int16_t lx = controller_ ? SDL_GameControllerGetAxis(controller_, SDL_CONTROLLER_AXIS_LEFTX) : 0;
                    int16_t ly = controller_ ? SDL_GameControllerGetAxis(controller_, SDL_CONTROLLER_AXIS_LEFTY) : 0;
                    InputAction stick_dir = InputAction::None;
                    if (std::abs(lx) > std::abs(ly)) {
                        if (lx < -STICK_DEADZONE) stick_dir = InputAction::Left;
                        else if (lx > STICK_DEADZONE) stick_dir = InputAction::Right;
                    } else {
                        if (ly < -STICK_DEADZONE) stick_dir = InputAction::Up;
                        else if (ly > STICK_DEADZONE) stick_dir = InputAction::Down;
                    }
                    if (stick_dir != held_dir_) {
                        held_dir_ = stick_dir;
                        if (stick_dir != InputAction::None) {
                            dir_press_ms_ = now_ms;
                            dir_last_repeat_ms_ = now_ms;
                            return stick_dir;
                        }
                    }
                }
                break;
            }

            // Raw joystick fallback for OpenOrbis PS4 SDL2 joystick driver
            case SDL_JOYBUTTONDOWN: {
                if (using_gc_) break;
                switch (ev.jbutton.button) {
                    case 0: return InputAction::Cross;
                    case 1: return InputAction::Circle;
                    case 2: return InputAction::Square;
                    case 3: return InputAction::Triangle;
                    case 6: return InputAction::Options;
                    case 9: return InputAction::L1;
                    case 10: return InputAction::R1;
                    case 11:
                        held_dir_ = InputAction::Up; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Up;
                    case 12:
                        held_dir_ = InputAction::Down; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Down;
                    case 13:
                        held_dir_ = InputAction::Left; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Left;
                    case 14:
                        held_dir_ = InputAction::Right; dir_press_ms_ = now_ms; dir_last_repeat_ms_ = now_ms;
                        return InputAction::Right;
                    default: break;
                }
                break;
            }

            case SDL_JOYBUTTONUP: {
                if (using_gc_) break;
                if (ev.jbutton.button >= 11 && ev.jbutton.button <= 14) {
                    held_dir_ = InputAction::None;
                }
                break;
            }

            case SDL_JOYAXISMOTION: {
                if (using_gc_ || !joystick_) break;
                if (ev.jaxis.axis == 4) {
                    bool down = ev.jaxis.value > TRIGGER_THRESHOLD;
                    if (down && !l2_down_) { l2_down_ = true; return InputAction::L2; }
                    if (!down) l2_down_ = false;
                } else if (ev.jaxis.axis == 5) {
                    bool down = ev.jaxis.value > TRIGGER_THRESHOLD;
                    if (down && !r2_down_) { r2_down_ = true; return InputAction::R2; }
                    if (!down) r2_down_ = false;
                } else if (ev.jaxis.axis == 0 || ev.jaxis.axis == 1) {
                    int16_t lx = SDL_JoystickGetAxis(joystick_, 0);
                    int16_t ly = SDL_JoystickGetAxis(joystick_, 1);
                    InputAction stick_dir = InputAction::None;
                    if (std::abs(lx) > std::abs(ly)) {
                        if (lx < -STICK_DEADZONE) stick_dir = InputAction::Left;
                        else if (lx > STICK_DEADZONE) stick_dir = InputAction::Right;
                    } else {
                        if (ly < -STICK_DEADZONE) stick_dir = InputAction::Up;
                        else if (ly > STICK_DEADZONE) stick_dir = InputAction::Down;
                    }
                    if (stick_dir != held_dir_) {
                        held_dir_ = stick_dir;
                        if (stick_dir != InputAction::None) {
                            dir_press_ms_ = now_ms;
                            dir_last_repeat_ms_ = now_ms;
                            return stick_dir;
                        }
                    }
                }
                break;
            }

            case SDL_KEYDOWN: {
                switch (ev.key.keysym.sym) {
                    case SDLK_UP:
                    case SDLK_w:      return InputAction::Up;
                    case SDLK_DOWN:
                    case SDLK_s:      return InputAction::Down;
                    case SDLK_LEFT:
                    case SDLK_a:      return InputAction::Left;
                    case SDLK_RIGHT:
                    case SDLK_d:      return InputAction::Right;
                    case SDLK_RETURN:
                    case SDLK_SPACE:  return InputAction::Cross;
                    case SDLK_ESCAPE:
                    case SDLK_BACKSPACE: return InputAction::Circle;
                    case SDLK_x:
                    case SDLK_DELETE: return InputAction::Square;
                    case SDLK_y:
                    case SDLK_r:      return InputAction::Triangle;
                    case SDLK_q:
                    case SDLK_PAGEUP: return InputAction::L1;
                    case SDLK_e:
                    case SDLK_PAGEDOWN: return InputAction::R1;
                    case SDLK_z:
                    case SDLK_LEFTBRACKET: return InputAction::L2;
                    case SDLK_c:
                    case SDLK_RIGHTBRACKET: return InputAction::R2;
                    case SDLK_TAB:
                    case SDLK_o:      return InputAction::Options;
                    default: break;
                }
                break;
            }

            default: break;
        }
    }

    // Handle smooth directional hold repeat for D-Pad / Analog Stick
    if (held_dir_ != InputAction::None) {
        if (now_ms - dir_press_ms_ >= REPEAT_DELAY_MS &&
            now_ms - dir_last_repeat_ms_ >= REPEAT_RATE_MS) {
            dir_last_repeat_ms_ = now_ms;
            return held_dir_;
        }
    }

    return InputAction::None;
}
