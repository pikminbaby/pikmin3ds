// AUTO-GENERATED do-nothing stubs (tools/genstubs.py). Replace by hand where behaviour is needed.
#include "pc_port/pc_window.h"
// (the mouse-cursor delta is the gyro now: ctr_gyro.cpp)
void pc_window_set_swap_interval(int interval) {}
void pc_window_set_rs_aim(int mode, float sens) {}
void pc_window_set_pad_scheme(int scheme) {}
int pc_window_scheme_default_gamepad_binding(int scheme, int action) { return int(); }
void pc_window_set_key_binding(int action, SDL_Scancode scancode) {}
SDL_Scancode pc_window_get_key_binding(int action) { return SDL_Scancode(); }
void pc_window_set_key_binding2(int action, SDL_Scancode scancode) {}
SDL_Scancode pc_window_get_key_binding2(int action) { return SDL_Scancode(); }
SDL_Scancode pc_window_default_key_binding2(int action) { return SDL_Scancode(); }
bool pc_window_swarm_held_p2(void) { return bool(); }
bool pc_window_take_lockon_press(int player) { return bool(); }
bool pc_window_take_bomb_press(int player) { return bool(); }
const char* pc_window_binding_name(int binding) { return nullptr; }
Uint32 pc_window_take_mouse_pressed(void) { return Uint32(); }
const char* pc_window_get_key_action_name(int action) { return nullptr; }
void pc_window_set_gamepad_binding(int action, int button) {}
int pc_window_get_gamepad_binding(int action) { return int(); }
void pc_window_set_gamepad_binding_p2(int action, int button) {}
const char* pc_window_get_gamepad_button_name(int button) { return nullptr; }
int pc_window_gamepad_first_held_binding(SDL_GameController* controller) { return int(); }
bool pc_window_gamepad_bind_held(SDL_GameController* controller, int bind) { return bool(); }
bool pc_window_gamepad_any_held(SDL_GameController* controller) { return bool(); }
void pc_window_set_stick_dead_zone(int deadZone) {}
void pc_window_set_stick_invert(int flags) {}
void pc_window_set_cstick_invert(int flags) {}
void pc_window_input_reset_assignment(void) {}
void pc_window_input_assign(int player, int kind, int gamepadId) {}
int pc_window_get_keyboard_owner(void) { return int(); }
const char* pc_window_gamepad_name(int gamepadId) { return nullptr; }
bool pc_window_take_button_press(int* kind, int* gamepadId) { return bool(); }
void pc_window_discard_button_presses(void) {}
bool pc_window_last_input_is_gamepad(void) { return bool(); }
void pc_window_note_text_window_input(void) {}
void pc_window_message_control_label(char tag, char* buf, unsigned bufSize) {}
int pc_window_prompt_uses_gamepad(void) { return int(); }
void pc_window_key_prompt_label(char tag, char* buf, unsigned bufSize) {}
void pc_window_set_prompt_player(int player) {}
void pc_window_set_display_mode(int mode) {}
void pc_window_set_window_size(int w, int h) {}
int pc_window_get_display_index(void) { return int(); }
void pc_window_set_refresh_rate(double hz) {}
void pc_window_set_vsync_enabled(bool enabled) {}
void pc_window_set_control_mode(int mode) {}
int pc_window_get_control_mode(void) { return int(); }
void pc_window_set_mouse_sensitivity(float sensitivity) {}
void pc_window_set_settings_menu_open(bool open) {}
void pc_window_set_menu_overlay(bool open) {}
bool pc_window_gameplay_pointer_free(void) { return bool(); }
s8 pc_window_get_virtual_cursor_x(void) { return s8(); }
s8 pc_window_get_virtual_cursor_y(void) { return s8(); }
void pc_window_add_cursor_delta(float dx, float dy) {}
void pc_window_add_camera_pitch(float normalizedDy) {}
float pc_window_take_camera_pitch(void) { return float(); }
int pc_window_take_wheel_steps(void) { return int(); }
