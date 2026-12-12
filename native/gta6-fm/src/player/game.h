#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef void (*game_log_fn)(const char *fmt, ...);

pid_t game_find_gta(void);
int game_init(game_log_fn log);
int game_add_custom(void);
int game_install_caves(void);
void game_cleanup_caves(void);
int game_poll_custom(void);
int game_in_vehicle(void);
pid_t game_get_pid(void);
int game_alive(void);
void game_update_name(const char *title);
int game_poll_pad(void);
void game_tune_custom(void);
int game_check_readd(void);
int game_coexist_info(void);

#define GMENU_NONE    0
#define GMENU_TOGGLE  1
#define GMENU_UP      2
#define GMENU_DOWN    3
#define GMENU_LEFT    4
#define GMENU_RIGHT   5
#define GMENU_CROSS   6
#define GMENU_CIRCLE  7
#define GMENU_L1      8
#define GMENU_R1      9
#define GMENU_TRIANGLE 10
#define GMENU_SQUARE   11
#define GMENU_QUICK_PAUSE 12
void game_set_button(const char *action, const char *combo);
int game_has_bridge(void);
/* Returns 1 when the v2 MVFG/native-FM menu handshake is ready, 0 when MVFG
 * is absent, and -1 when it was detected but did not answer with v2. */
int game_wait_bridge(void);
int game_bridge_native_ready(void);
int game_bridge_read(uint32_t offset, void *dst, size_t len);
int game_bridge_write(uint32_t offset, const void *src, size_t len);
uint32_t bridge_pad_read_raw(void);
uint32_t game_pad_read_direct(void);
void game_set_pad_suppress(int on);
uint32_t game_current_station_hash(void);
const char *game_station_name(uint32_t hash);
int game_station_is_custom(void);
void game_dump_stations(void);
int game_menu_poll(int menu_open);
void game_kern_lock(void);
void game_kern_unlock(void);
int  game_dmap_write(uint64_t va, void *buf, size_t len);
