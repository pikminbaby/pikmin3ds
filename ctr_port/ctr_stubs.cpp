// 3DS: do-nothing replacements for desktop-only features
// (Discord, LiveSplit, native file dialogs, texture packs, HD model import).
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

extern "C" {
void pc_discord_init(const char*) {}
void pc_discord_shutdown(void) {}
void pc_discord_set_playing(const char*, const char*, const char*) {}
}

void pc_livesplit_update(bool, bool, uint64_t) {}
bool pc_livesplit_connected(void) { return false; }
void pc_livesplit_start(void) {}
void pc_livesplit_split(uint64_t) {}
void pc_livesplit_reset(void) {}

enum PcFileDialogState { PC_FILE_DIALOG_IDLE, PC_FILE_DIALOG_PENDING, PC_FILE_DIALOG_DONE };
bool pc_file_dialog_begin(int, const char*, const char*, const char*) { return false; }
PcFileDialogState pc_file_dialog_poll(int*, bool*, char*, size_t) { return PC_FILE_DIALOG_IDLE; }
bool pc_file_dialog_busy(void) { return false; }
void pc_file_dialog_close(void) {}

void pc_texpack_request_enable(void) {}
void pc_texpack_request_disable(void) {}
bool pc_texpack_enabled(void) { return false; }
void pc_texpack_select_pack(const char*) {}
const std::string& pc_texpack_selected_pack(void) { static std::string s; return s; }
std::vector<std::string> pc_texpack_list_packs(void) { return {}; }
void pc_texpack_init(void) {}
const char* pc_texpack_status(void) { return "unavailable on 3DS"; }
void pc_texpack_stats(size_t* a, size_t* b, size_t* c) { if (a) *a = 0; if (b) *b = 0; if (c) *c = 0; }
bool pc_texpack_try_upload(const char*, unsigned int, int*, size_t*) { return false; }

int pc_hd_models_convert_sources(void) { return 0; }
int pc_texpack_install_zip(const char*, char*, unsigned long, const char*) { return 0; }
int pc_hd_models_convert_file(const char*, int, char*, unsigned long) { return 0; }
int pc_hd_models_identify(const char*) { return 0; }
std::vector<std::string> pc_hd_models_row_files(int) { return {}; }
std::string pc_pikmin2_dir_file(void) { return std::string(); }
bool pc_pikmin2_detected(void) { return false; }
int pc_hd_models_import_pikmin2(void) { return 0; }
