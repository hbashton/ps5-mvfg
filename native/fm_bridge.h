/* Shared MVFG 0.9 <-> GTA6-FM bridge. Keep this layout in sync on both sides. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define FM_BRIDGE_OFF UINT32_C(0x0e7c5800)
#define FM_BRIDGE_MAGIC UINT64_C(0x4742444d46365347) /* "GS6FMDBG" */
#define FM_LAYER_MAGIC UINT64_C(0x5259414c4d465347)  /* "GSFMLAYR" */

#define FM_BRIDGE_ABI 3u
#define FM_BRIDGE_RESERVED_BYTES 0x800u

#define FM_CAP_NATIVE_MENU (1u << 0)
#define FM_CAP_COMMANDS    (1u << 1)
#define FM_CAP_STATE       (1u << 2)
#define FM_CAP_REQUIRED (FM_CAP_NATIVE_MENU | FM_CAP_COMMANDS | FM_CAP_STATE)

#define FM_MAX_TW 4u
#define FM_MAX_TH 8u
#define FM_TILE_TEXELS 16384u
#define FM_COL_BYTES (FM_MAX_TW * FM_MAX_TH * FM_TILE_TEXELS * 4u)
#define FM_ALPHA_BYTES (FM_MAX_TW * FM_MAX_TH * FM_TILE_TEXELS)
#define FM_BUF_BYTES (FM_COL_BYTES + FM_ALPHA_BYTES)

#define FM_COMMAND_CAP 16u
#define FM_TITLE_BYTES 128u
#define FM_CATEGORY_BYTES 48u
#define FM_DETAIL_BYTES 64u
#define FM_PICKER_VISIBLE 8u
#define FM_PICKER_NAME_BYTES 80u

enum fm_picker_flag {
    FM_PICKER_FLAG_STATION = 1u << 0,
    FM_PICKER_FLAG_FAVORITE = 1u << 1,
    FM_PICKER_FLAG_RECENT = 1u << 2,
    FM_PICKER_FLAG_REMOVE_CONFIRM = 1u << 3
};

enum fm_service_state {
    FM_SERVICE_OFFLINE = 0,
    FM_SERVICE_READY = 1,
    FM_SERVICE_ERROR = 2
};

enum fm_state_flag {
    FM_FLAG_PAUSED       = 1u << 0,
    FM_FLAG_USER_PAUSED  = 1u << 1,
    FM_FLAG_AUTO_PAUSED  = 1u << 2,
    FM_FLAG_CUSTOM_ACTIVE= 1u << 3,
    FM_FLAG_IN_VEHICLE   = 1u << 4,
    FM_FLAG_SHUFFLE      = 1u << 5,
    FM_FLAG_WIDGET       = 1u << 6,
    FM_FLAG_PICKER_OPEN  = 1u << 7,
    FM_FLAG_REMOVE_CONFIRM = 1u << 8,
    FM_FLAG_SPOTIFY_PAIRING = 1u << 9,
    FM_FLAG_SPOTIFY_DISCONNECTED = 1u << 10,
    FM_FLAG_SPOTIFY_REAUTHORIZE = 1u << 11,
    FM_FLAG_SPOTIFY_READY = 1u << 12,
    FM_FLAG_SPOTIFY_ERROR = 1u << 13
};

enum fm_command_type {
    FM_CMD_NONE = 0,
    FM_CMD_MENU_OPEN = 1,
    FM_CMD_MENU_CLOSE = 2,
    FM_CMD_TOGGLE_PAUSE = 3,
    FM_CMD_PREVIOUS = 4,
    FM_CMD_NEXT = 5,
    FM_CMD_VOLUME_DELTA = 6,
    FM_CMD_TOGGLE_SHUFFLE = 7,
    FM_CMD_REFRESH = 8,
    FM_CMD_CATEGORY_DELTA = 9,
    FM_CMD_SOURCE_PICKER_OPEN = 10,
    FM_CMD_PICKER_MOVE = 11,
    FM_CMD_PICKER_SELECT = 12,
    FM_CMD_PICKER_BACK = 13,
    FM_CMD_PICKER_REMOVE = 14,
    FM_CMD_PICKER_CONFIRM = 15,
    FM_CMD_PICKER_CANCEL = 16,
    FM_CMD_SPOTIFY_RETRY = 17
};

enum fm_command_result {
    FM_ACK_OK = 0,
    FM_ACK_REJECTED = 1,
    FM_ACK_BUSY = 2
};

struct fm_bridge_command {
    uint32_t seq;
    uint32_t type;
    int32_t arg;
    int32_t reserved;
};

struct fm_bridge_state {
    uint32_t service_state;
    uint32_t flags;
    int32_t volume;
    int32_t track_index;
    int32_t track_count;
    char title[FM_TITLE_BYTES];
    char category[FM_CATEGORY_BYTES];
    char detail[FM_DETAIL_BYTES];
    uint32_t picker_count;
    uint32_t picker_start;
    uint32_t picker_selected;
    uint32_t picker_flags;
    char picker_items[FM_PICKER_VISIBLE][FM_PICKER_NAME_BYTES];
};

struct fm_bridge {
    /* ABI v1 prefix: unchanged for existing frame/widget overlay code. */
    uint64_t magic;
    uint32_t mvfg_menu_open;
    uint32_t pad_buttons;
    uint64_t pad_seq;
    uint64_t buf_va[2];
    uint64_t buf_bytes;
    uint64_t fm_magic;
    uint32_t fm_tx0, fm_ty0;
    uint32_t fm_tw, fm_th;
    uint64_t fm_col_va;
    uint64_t fm_alpha_va;
    float fm_alpha;
    uint32_t fm_hdr;
    uint32_t fm_active;
    uint32_t fm_menu_open;
    uint64_t fm_seq;

    /* ABI v2 negotiation and heartbeat. MVFG publishes the ABI and caps first;
     * GTA6-FM publishes its caps only after validating the whole header. */
    uint32_t abi_version;
    uint32_t struct_bytes;
    uint32_t mvfg_caps;
    uint32_t fm_caps;
    uint64_t mvfg_heartbeat_ms;
    uint64_t fm_heartbeat_ms;

    /* State seqlock: writer sets odd, copies state, then sets the next even seq. */
    uint32_t state_seq;
    struct fm_bridge_state state;

    /* Single-producer/single-consumer command ring. MVFG owns command_write,
     * GTA6-FM owns command_read; slots are published with release/acquire. */
    uint32_t command_write;
    uint32_t command_read;
    uint32_t command_ack_seq;
    uint32_t command_ack_result;
    struct fm_bridge_command commands[FM_COMMAND_CAP];
};

#if defined(__cplusplus)
static_assert(offsetof(fm_bridge, fm_magic) == 48, "FM bridge v1 layout");
static_assert(offsetof(fm_bridge, fm_seq) == 104, "FM bridge v1 layout");
static_assert(offsetof(fm_bridge, abi_version) == 112, "FM bridge v2 extension offset");
static_assert(sizeof(fm_bridge) <= FM_BRIDGE_RESERVED_BYTES, "FM bridge exceeds reserved game BSS");
#else
_Static_assert(offsetof(struct fm_bridge, fm_magic) == 48, "FM bridge v1 layout");
_Static_assert(offsetof(struct fm_bridge, fm_seq) == 104, "FM bridge v1 layout");
_Static_assert(offsetof(struct fm_bridge, abi_version) == 112, "FM bridge v2 extension offset");
_Static_assert(sizeof(struct fm_bridge) <= FM_BRIDGE_RESERVED_BYTES, "FM bridge exceeds reserved game BSS");
#endif
