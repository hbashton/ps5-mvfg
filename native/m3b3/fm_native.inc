/* Native FM controls for MVFG 0.9. The game-thread pad hook only navigates this
 * model and appends commands to the bounded bridge ring. The menu worker reads
 * the FM snapshot and the existing present path draws the screen. */
#include "fm_bridge.h"
#include <time.h>

#define FM_BRIDGE_ADDR (GAME_BASE + (uint64_t)FM_BRIDGE_OFF)

static volatile fm_bridge *g_fm_bridge = nullptr;
static bool g_fm_ready = false;
static volatile uint32_t g_fm_state_seen = 0;
static uint64_t g_fm_last_heartbeat = 0;
static uint32_t g_fm_last_ack = 0;
static fm_bridge_state g_fm_state = {};
static char g_fm_value[MD_MAX_ITEMS][FM_TITLE_BYTES] = {};
static char g_fm_help_now[FM_DETAIL_BYTES] = {};
static bool g_fm_model_changed = true;

static uint64_t fm_monotonic_ms(void)
{
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void fm_native_init(void)
{
    /* This BSS slot is reserved by the integrated payload. Initialize it
     * before the companion creates /data/gta6-fm so startup order is harmless. */
    volatile fm_bridge *b = (volatile fm_bridge *)(uintptr_t)FM_BRIDGE_ADDR;
    const uint64_t magic = __atomic_load_n(&b->magic, __ATOMIC_ACQUIRE);
    if (magic == FM_BRIDGE_MAGIC)
    {
        const uint32_t version = __atomic_load_n(&b->abi_version, __ATOMIC_ACQUIRE);
        const uint32_t bytes = __atomic_load_n(&b->struct_bytes, __ATOMIC_ACQUIRE);
        if (version != FM_BRIDGE_ABI || bytes < sizeof(fm_bridge))
        {
            flog("/data/ps5-framegen-logs/ps5-worker.txt",
                 "fm: reserved bridge has an incompatible version; native controls disabled\n");
            return;
        }
        g_fm_bridge = b;
    }
    else if (magic == 0)
    {
        memset((void *)b, 0, sizeof(fm_bridge));
        b->abi_version = FM_BRIDGE_ABI;
        b->struct_bytes = sizeof(fm_bridge);
        b->mvfg_caps = FM_CAP_REQUIRED;
        b->mvfg_heartbeat_ms = fm_monotonic_ms();
        __atomic_store_n(&b->magic, FM_BRIDGE_MAGIC, __ATOMIC_RELEASE);
        g_fm_bridge = b;
    }
    else
    {
        flog("/data/ps5-framegen-logs/ps5-worker.txt",
             "fm: reserved bridge is occupied by unknown data; native controls disabled\n");
        return;
    }
    flog("/data/ps5-framegen-logs/ps5-worker.txt",
         "fm: v3 bridge initialized at %#llx (%u bytes); waiting for GTA6-FM\n",
         (unsigned long long)FM_BRIDGE_ADDR, (unsigned)sizeof(fm_bridge));
}

static void fm_native_build_model(void)
{
    const fm_bridge_state s = g_fm_state;
    if (s.flags & FM_FLAG_PICKER_OPEN)
    {
        int visible = 0;
        if (s.picker_start < s.picker_count)
        {
            const uint32_t left = s.picker_count - s.picker_start;
            visible = (int)(left < FM_PICKER_VISIBLE ? left : FM_PICKER_VISIBLE);
        }
        for (int i = 0; i < visible; i++)
        {
            md_item row = {};
            row.icon = i == (int)s.picker_selected - (int)s.picker_start ? "›" : "♪";
            row.label = s.picker_items[i][0] ? s.picker_items[i] : "Spotify source";
            row.nvals = 0;
            if (s.flags & FM_FLAG_REMOVE_CONFIRM)
                row.help = "Cross confirms station removal · Circle cancels";
            else if (s.flags & FM_FLAG_SPOTIFY_REAUTHORIZE)
                row.help = "Spotify needs pairing again · choose Refresh to pair";
            else if (s.flags & FM_FLAG_SPOTIFY_PAIRING)
                row.help = "Pair GTA6-FM from the Spotify phone app on this network";
            else if (s.flags & FM_FLAG_SPOTIFY_DISCONNECTED)
                row.help = "Spotify is disconnected · choose Refresh to reconnect";
            else if (s.flags & FM_FLAG_SPOTIFY_ERROR)
                row.help = s.detail[0] ? s.detail : "Spotify needs attention · choose Refresh to retry or pair";
            else if (s.picker_flags & FM_PICKER_FLAG_STATION)
                row.help = "Cross selects · Triangle removes after confirmation";
            else if (s.picker_flags & FM_PICKER_FLAG_FAVORITE)
                row.help = "Cross plays · Triangle removes this local favorite";
            else if (s.picker_flags & FM_PICKER_FLAG_RECENT)
                row.help = "Cross plays and saves · Circle returns";
            else
                row.help = "Cross selects · Circle returns";
            row.info = true;
            g_md_fm_rows[i] = row;
        }
        if (!visible)
        {
            md_item row = {};
            row.icon = "♪";
            row.label = "No sources available";
            row.nvals = 0;
            row.help = s.detail[0] ? s.detail : "Circle returns to FM controls";
            row.info = true;
            g_md_fm_rows[0] = row;
            visible = 1;
        }
        g_md_fm_count = visible;
        const int selected_row = (int)s.picker_selected - (int)s.picker_start;
        g_menu_sel = selected_row >= 0 && selected_row < visible ? selected_row : 0;
        g_md_fm_picker_open = true;
        g_fm_model_changed = true;
        return;
    }
    g_md_fm_picker_open = false;
    static const char *const labels[MD_MAX_ITEMS] = {
        "Now playing", "Playlist", "Playback", "Previous", "Next", "Volume", "Order", "Refresh library"};
    static const char *const icons[MD_MAX_ITEMS] = {"♪", "▣", "▶", "◀", "▶", "▤", "↻", "⚙"};
    static const char *const helps[MD_MAX_ITEMS] = {
        "Current item and game radio status.",
        "Left / right changes the active playlist or station category.",
        "Cross toggles user pause; automatic game pause still takes priority.",
        "Play the previous item in the current playlist.",
        "Play the next item in the current playlist.",
        "Left / right changes volume by five percent.",
        "Cross, left, or right toggles shuffle for the playlist.",
        "Rescan local files, stations, and Spotify contexts."};

    snprintf(g_fm_value[0], sizeof g_fm_value[0], "%s", s.title[0] ? s.title : "Connecting to GTA6-FM");
    snprintf(g_fm_value[1], sizeof g_fm_value[1], "%s", s.category[0] ? s.category : "NO PLAYLIST");
    if (s.flags & FM_FLAG_SPOTIFY_REAUTHORIZE)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Spotify needs pairing again · Cross Retry on Refresh");
    else if (s.flags & FM_FLAG_SPOTIFY_DISCONNECTED)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Spotify is disconnected · open Playlist to choose another source");
    else if (s.flags & FM_FLAG_SPOTIFY_PAIRING)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Pair GTA6-FM from Spotify on a phone on the same network");
    else if ((s.flags & FM_FLAG_SPOTIFY_READY) && strcmp(s.category, "Spotify") == 0)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Spotify Premium connected · %s", s.detail);
    else if ((s.flags & FM_FLAG_SPOTIFY_ERROR) && strcmp(s.category, "Spotify") == 0)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Spotify needs attention · %s", s.detail);
    else if (strcmp(s.category, "Spotify") == 0)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Spotify · %s", s.detail);
    else if (s.flags & FM_FLAG_CUSTOM_ACTIVE)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Game radio: Custom active · %s", s.detail);
    else if (s.flags & FM_FLAG_IN_VEHICLE)
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Game radio: off or another station · %s", s.detail);
    else
        snprintf(g_fm_help_now, sizeof g_fm_help_now, "Game radio: outside vehicle · %s", s.detail);
    if (s.flags & FM_FLAG_USER_PAUSED)
        snprintf(g_fm_value[2], sizeof g_fm_value[2], "USER PAUSE");
    else if (s.flags & FM_FLAG_AUTO_PAUSED)
        snprintf(g_fm_value[2], sizeof g_fm_value[2], "AUTO PAUSE");
    else
        snprintf(g_fm_value[2], sizeof g_fm_value[2], "PLAYING");
    g_fm_value[3][0] = 0;
    g_fm_value[4][0] = 0;
    snprintf(g_fm_value[5], sizeof g_fm_value[5], "%d%%", s.volume);
    snprintf(g_fm_value[6], sizeof g_fm_value[6], "%s", (s.flags & FM_FLAG_SHUFFLE) ? "SHUFFLE" : "IN ORDER");
    if ((s.flags & (FM_FLAG_SPOTIFY_REAUTHORIZE | FM_FLAG_SPOTIFY_ERROR |
                    FM_FLAG_SPOTIFY_DISCONNECTED)) && strcmp(s.category, "Spotify") == 0)
        snprintf(g_fm_value[7], sizeof g_fm_value[7], "%s",
                 (s.flags & FM_FLAG_SPOTIFY_REAUTHORIZE) ? "PAIR AGAIN" : "RETRY / PAIR");
    else if (s.track_count > 0)
        snprintf(g_fm_value[7], sizeof g_fm_value[7], "%d ITEMS", s.track_count);
    else
        snprintf(g_fm_value[7], sizeof g_fm_value[7], "RESCAN");

    for (int i = 0; i < MD_MAX_ITEMS; i++)
    {
        md_item row = {};
        row.icon = icons[i];
        row.label = labels[i];
        row.nvals = i == 3 || i == 4 || i == 7 ? 0 : 1;
        row.vals[0] = g_fm_value[i];
        row.help = i == 0 ? g_fm_help_now : helps[i];
        row.info = i == 0;
        g_md_fm_rows[i] = row;
    }
    g_md_fm_count = MD_MAX_ITEMS;
    g_fm_model_changed = true;
}

/* Called on the menu worker, never from the pad hook. */
static void fm_native_poll(void)
{
    volatile fm_bridge *b = g_fm_bridge;
    if (!b)
        return;

    const uint64_t now = fm_monotonic_ms();
    if (now - g_fm_last_heartbeat >= 250u)
    {
        g_fm_last_heartbeat = now;
        __atomic_store_n(&b->mvfg_heartbeat_ms, now, __ATOMIC_RELEASE);
    }

    const uint64_t magic = __atomic_load_n(&b->magic, __ATOMIC_ACQUIRE);
    const uint32_t version = __atomic_load_n(&b->abi_version, __ATOMIC_ACQUIRE);
    const uint32_t bytes = __atomic_load_n(&b->struct_bytes, __ATOMIC_ACQUIRE);
    const uint32_t mvfg_caps = __atomic_load_n(&b->mvfg_caps, __ATOMIC_ACQUIRE);
    const uint32_t fm_caps = __atomic_load_n(&b->fm_caps, __ATOMIC_ACQUIRE);
    const uint64_t fm_heartbeat = __atomic_load_n(&b->fm_heartbeat_ms, __ATOMIC_ACQUIRE);
    const bool ready = magic == FM_BRIDGE_MAGIC && version == FM_BRIDGE_ABI && bytes >= sizeof(fm_bridge) &&
                       (mvfg_caps & FM_CAP_REQUIRED) == FM_CAP_REQUIRED &&
                       (fm_caps & FM_CAP_REQUIRED) == FM_CAP_REQUIRED && fm_heartbeat && now >= fm_heartbeat &&
                       now - fm_heartbeat <= 1500u;
    const bool was_ready = __atomic_load_n(&g_fm_ready, __ATOMIC_ACQUIRE);
    if (ready != was_ready)
    {
        __atomic_store_n(&g_fm_ready, ready, __ATOMIC_RELEASE);
        g_menu_change++;
        flog("/data/ps5-framegen-logs/ps5-worker.txt", "fm: v3 backend %s\n", ready ? "ready" : "lost");
    }

    bool copied = false;
    for (int tries = 0; tries < 3; tries++)
    {
        const uint32_t before = __atomic_load_n(&b->state_seq, __ATOMIC_ACQUIRE);
        if (before & 1u)
            continue;
        fm_bridge_state snapshot = {};
        memcpy(&snapshot, (const void *)&b->state, sizeof snapshot);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t after = __atomic_load_n(&b->state_seq, __ATOMIC_ACQUIRE);
        if (before == after && !(after & 1u))
        {
            /* Bound strings from a peer even if it crashes mid-write or an
             * incompatible payload advertises the same ABI by mistake. */
            snapshot.title[sizeof(snapshot.title) - 1] = 0;
            snapshot.category[sizeof(snapshot.category) - 1] = 0;
            snapshot.detail[sizeof(snapshot.detail) - 1] = 0;
            for (unsigned i = 0; i < FM_PICKER_VISIBLE; i++)
                snapshot.picker_items[i][FM_PICKER_NAME_BYTES - 1] = 0;
            if (after != g_fm_state_seen)
            {
                g_fm_state = snapshot;
                g_fm_state_seen = after;
                g_fm_model_changed = true;
                g_menu_change++;
            }
            copied = true;
            break;
        }
    }
    const uint32_t ack = __atomic_load_n(&b->command_ack_seq, __ATOMIC_ACQUIRE);
    if (ack != g_fm_last_ack)
    {
        g_fm_last_ack = ack;
        const uint32_t result = __atomic_load_n(&b->command_ack_result, __ATOMIC_ACQUIRE);
        if (result != FM_ACK_OK)
            g_menu_change++;
    }

    mpad_lock();
    if (g_menu_open && g_menu_page == MD_PAGE_FM && !ready)
    {
        g_menu_open = false;
        g_menu_page = 0;
        g_mpad_hold = true;
        g_menu_change++;
    }
    if (g_fm_model_changed && copied)
    {
        fm_native_build_model();
        g_fm_model_changed = false;
    }
    mpad_unlock();
}

static bool fm_native_send(uint32_t type, int32_t arg)
{
    volatile fm_bridge *b = g_fm_bridge;
    if (!b || !__atomic_load_n(&g_fm_ready, __ATOMIC_ACQUIRE))
        return false;
    const uint32_t write_seq = __atomic_load_n(&b->command_write, __ATOMIC_RELAXED);
    const uint32_t read_seq = __atomic_load_n(&b->command_read, __ATOMIC_ACQUIRE);
    if ((uint32_t)(write_seq - read_seq) >= FM_COMMAND_CAP)
        return false;
    fm_bridge_command cmd = {write_seq + 1u, type, arg, 0};
    memcpy((void *)&b->commands[write_seq % FM_COMMAND_CAP], &cmd, sizeof cmd);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&b->command_write, write_seq + 1u, __ATOMIC_RELEASE);
    return true;
}

static void fm_native_close(void)
{
    if (g_menu_page != MD_PAGE_FM)
        return;
    g_menu_open = false;
    g_menu_page = 0;
    g_mpad_hold = true;
    fm_native_send(FM_CMD_MENU_CLOSE, 0);
    g_menu_change++;
}

static void fm_native_toggle(void)
{
    if (g_menu_page == MD_PAGE_FM)
    {
        fm_native_close();
        return;
    }
    if (g_menu_open || !g_fm_ready)
        return;
    if (!fm_native_send(FM_CMD_MENU_OPEN, 0))
        return;
    g_menu_open = true;
    g_menu_page = MD_PAGE_FM;
    g_menu_sel = 0;
    g_mpad_hold = true;
    g_menu_opens++;
    g_menu_change++;
}

static void fm_native_input(uint32_t pressed, uint32_t nav)
{
    if (g_fm_state.flags & FM_FLAG_PICKER_OPEN)
    {
        uint32_t command = FM_CMD_NONE;
        int32_t arg = 0;
        if (nav & MB_UP) command = FM_CMD_PICKER_MOVE, arg = -1;
        else if (nav & MB_DOWN) command = FM_CMD_PICKER_MOVE, arg = 1;
        if (pressed & MB_CIRCLE)
            command = (g_fm_state.flags & FM_FLAG_REMOVE_CONFIRM) ? FM_CMD_PICKER_CANCEL : FM_CMD_PICKER_BACK;
        else if (pressed & MB_TRIANGLE)
            command = FM_CMD_PICKER_REMOVE;
        else if (pressed & MB_CROSS)
            command = (g_fm_state.flags & FM_FLAG_REMOVE_CONFIRM) ? FM_CMD_PICKER_CONFIRM : FM_CMD_PICKER_SELECT;
        if (command != FM_CMD_NONE && !fm_native_send(command, arg))
            g_menu_change++;
        return;
    }
    const int count = g_md_fm_count;
    if (count <= 0)
        return;
    if (g_menu_sel >= count)
        g_menu_sel = count - 1;
    if (nav & MB_UP)
        g_menu_sel = (g_menu_sel + count - 1) % count, g_menu_change++;
    if (nav & MB_DOWN)
        g_menu_sel = (g_menu_sel + 1) % count, g_menu_change++;
    if (pressed & MB_CIRCLE)
    {
        fm_native_close();
        return;
    }
    const int selected = g_menu_sel;
    uint32_t command = FM_CMD_NONE;
    int32_t arg = 0;
    if (selected == 1 && (pressed & MB_CROSS))
        command = FM_CMD_SOURCE_PICKER_OPEN;
    else if (selected == 1 && (pressed & (MB_LEFT | MB_RIGHT)))
        command = FM_CMD_CATEGORY_DELTA, arg = (pressed & MB_LEFT) ? -1 : 1;
    else if (selected == 5 && (pressed & (MB_LEFT | MB_RIGHT)))
        command = FM_CMD_VOLUME_DELTA, arg = (pressed & MB_RIGHT) ? 5 : -5;
    else if (selected == 6 && (pressed & (MB_LEFT | MB_RIGHT | MB_CROSS)))
        command = FM_CMD_TOGGLE_SHUFFLE;
    else if (pressed & MB_CROSS)
    {
        switch (selected)
        {
        case 2: command = FM_CMD_TOGGLE_PAUSE; break;
        case 3: command = FM_CMD_PREVIOUS; break;
        case 4: command = FM_CMD_NEXT; break;
        case 5: command = FM_CMD_VOLUME_DELTA, arg = 5; break;
        case 6: command = FM_CMD_TOGGLE_SHUFFLE; break;
        case 7:
            command = (g_fm_state.flags & (FM_FLAG_SPOTIFY_REAUTHORIZE |
                                           FM_FLAG_SPOTIFY_DISCONNECTED |
                                           FM_FLAG_SPOTIFY_ERROR)) &&
                      strcmp(g_fm_state.category, "Spotify") == 0
                ? FM_CMD_SPOTIFY_RETRY : FM_CMD_REFRESH;
            break;
        default: break;
        }
    }
    if (command != FM_CMD_NONE && !fm_native_send(command, arg))
        g_menu_change++; /* the queue is full or the service went away */
}
