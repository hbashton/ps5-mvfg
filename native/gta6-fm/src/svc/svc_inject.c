// PS5-Radio: start the speaker service.
// Sends the embedded service ELF to the HEN loader (port 9021) as a standalone process.
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "svc_inject.h"

extern uint8_t vr_svc_elf_start[];
extern uint8_t vr_svc_elf_end[];
__asm__(".section .rodata\n"
        ".global vr_svc_elf_start\n"
        ".global vr_svc_elf_end\n"
        ".type   vr_svc_elf_start, @object\n"
        ".type   vr_svc_elf_end, @object\n"
        ".align  16\n"
        "vr_svc_elf_start:\n"
        ".incbin \"" VR_SVC_ELF "\"\n"
        "vr_svc_elf_end:\n"
        ".previous\n");

struct vr_hdr { char magic[4]; uint8_t type, flags; uint16_t reserved; uint32_t seq; };

static void log_errno(void (*log)(const char *), const char *stage) {
    if (!log) return;
    int err = errno;
    char msg[128];
    snprintf(msg, sizeof msg, "%s failed (errno %d)", stage, err);
    log(msg);
}

static int service_alive_probe(int wait_ms, void (*log)(const char *)) {
    if (wait_ms <= 0) return 0;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) { log_errno(log, "speaker probe: socket"); return 0; }
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) {
        int err = errno;
        close(s);
        errno = err;
        log_errno(log, "speaker probe: nonblocking setup");
        return 0;
    }
    if (log) log("speaker probe: nonblocking UDP socket ready");
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(9110);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct vr_hdr p = {{'V', 'R', 'A', 'D'}, 4, 0, 0, 0};
    int ok = 0;
    int sent = 0;
    int attempts = 0;
    int last_error = 0;
    const char *error_stage = "speaker probe";
    int next_ping_ms = 0;
    int poll_no = 0;
    for (int elapsed = 0; elapsed < wait_ms && !ok;) {
        poll_no++;
        if (elapsed >= next_ping_ms) {
            attempts++;
            if (log) {
                char msg[80];
                snprintf(msg, sizeof msg, "speaker probe: sending PING attempt %d", attempts);
                log(msg);
            }
            if (sendto(s, &p, sizeof p, 0, (struct sockaddr *)&to, sizeof to) < 0) {
                last_error = errno;
                error_stage = "speaker probe sendto";
            } else {
                sent++;
                last_error = 0;
                if (log) log("speaker probe: PING sent; polling for PONG");
            }
            next_ping_ms += 100;
        }

        char r[64];
        if (log) {
            char msg[96];
            snprintf(msg, sizeof msg, "speaker probe: poll %d at %d ms; recv begin", poll_no, elapsed);
            log(msg);
        }
        ssize_t n = recv(s, r, sizeof r - 1, MSG_DONTWAIT);
        int recv_error = n < 0 ? errno : 0;
        if (log) {
            char msg[96];
            if (n < 0) snprintf(msg, sizeof msg, "speaker probe: poll %d recv rc %zd (errno %d)", poll_no, n, recv_error);
            else snprintf(msg, sizeof msg, "speaker probe: poll %d recv returned %zd bytes", poll_no, n);
            log(msg);
        }
        if (n < 0) {
            if (recv_error != EAGAIN && recv_error != EWOULDBLOCK && recv_error != EINTR) {
                last_error = recv_error;
                error_stage = "speaker probe recv";
                break;
            }
        } else if (n >= 4 && !memcmp(r, "PONG", 4)) {
            ok = 1;
        } else if (n > 0 && log) {
            char msg[88];
            snprintf(msg, sizeof msg, "speaker probe: ignored non-PONG response (%zd bytes)", n);
            log(msg);
        }

        int slice_ms = wait_ms - elapsed;
        if (slice_ms > 10) slice_ms = 10;
        if (log) {
            char msg[96];
            snprintf(msg, sizeof msg, "speaker probe: poll %d; wait %d ms begin", poll_no, slice_ms);
            log(msg);
        }
        int sleep_rc = usleep((useconds_t)slice_ms * 1000);
        int sleep_error = sleep_rc < 0 ? errno : 0;
        if (log) {
            char msg[96];
            if (sleep_rc < 0) snprintf(msg, sizeof msg, "speaker probe: poll %d wait interrupted (errno %d)", poll_no, sleep_error);
            else snprintf(msg, sizeof msg, "speaker probe: poll %d wait returned", poll_no);
            log(msg);
        }
        elapsed += slice_ms;
    }
    close(s);
    if (ok && log) log("speaker probe: received PONG from localhost:9110");
    else if (last_error) {
        errno = last_error;
        log_errno(log, error_stage);
    } else if (log && sent == 0) log("speaker probe: no PING was sent");
    else if (log) {
        char msg[96];
        snprintf(msg, sizeof msg, "speaker probe: no PONG after %d ms", wait_ms);
        log(msg);
    }
    return ok;
}

int vr_service_alive(int wait_ms) {
    return service_alive_probe(wait_ms, NULL);
}

static int to_loader(const uint8_t *b, size_t n, void (*log)(const char *)) {
    if (log) log("loader: opening TCP socket for localhost:9021");
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { log_errno(log, "loader socket"); return -1; }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(9021);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (log) log("loader: connecting to localhost:9021");
    if (connect(s, (struct sockaddr *)&a, sizeof a)) {
        int err = errno;
        close(s);
        errno = err;
        log_errno(log, "loader connect");
        return -1;
    }
    if (log) log("loader: connected; sending speaker service ELF");
    size_t off = 0;
    while (off < n) {
        ssize_t k = write(s, b + off, n - off);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) {
            int err = errno;
            close(s);
            if (k < 0) {
                errno = err;
                log_errno(log, "loader write");
            } else if (log) log("loader write returned zero bytes");
            return -1;
        }
        off += (size_t)k;
    }
    close(s);
    if (off != n) {
        if (log) {
            char msg[96];
            snprintf(msg, sizeof msg, "loader: short write (%zu of %zu bytes)", off, n);
            log(msg);
        }
        return -1;
    }
    if (log) {
        char msg[96];
        snprintf(msg, sizeof msg, "loader: sent %zu-byte speaker service ELF", off);
        log(msg);
    }
    return 0;
}

static void quit_old_service(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return;
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(9110);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct vr_hdr q = {{'V', 'R', 'A', 'D'}, 9, 0, 0, 1};
    sendto(s, &q, sizeof q, 0, (struct sockaddr *)&to, sizeof to);
    close(s);
}

static void kill_old_svc(void (*log)(const char *)) {
    int pid = 0;
    FILE *f = fopen("/data/gta6-fm/svc.pid", "r");
    if (f) { fscanf(f, "%d", &pid); fclose(f); }
    if (pid > 0 && kill(pid, 0) == 0) {
        char m[80]; snprintf(m, sizeof m, "killing old svc pid %d", pid);
        if (log) log(m);
        kill(pid, 9);
        for (int i = 0; i < 20; i++) {
            usleep(200000);
            if (kill(pid, 0) != 0) break;
            kill(pid, 9);
        }
    }
    unlink("/data/gta6-fm/svc.pid");
}

int vr_inject_service(void (*log)(const char *)) {
    if (log) log("speaker startup: cleaning stale service record");
    kill_old_svc(log);
    if (log) log("speaker startup: probing localhost:9110");
    if (service_alive_probe(300, log)) {
        if (log) log("old speaker service found, sending QUIT");
        quit_old_service();
        usleep(2000000);
        kill_old_svc(log);
    }
    if (log) log("speaker startup: probing complete; contacting loader");
    size_t sz = (size_t)(vr_svc_elf_end - vr_svc_elf_start);
    for (int attempt = 0; attempt < 2; attempt++) {
        char m[96];
        snprintf(m, sizeof m, "starting speaker service via loader (%zu bytes, attempt %d)", sz, attempt + 1);
        if (log) log(m);
        if (to_loader(vr_svc_elf_start, sz, log)) {
            if (log) log("loader not reachable");
            if (attempt == 1) return -1;
            usleep(1000000);
            continue;
        }
        if (log) log("service ELF sent to loader");
        for (int i = 0; i < 30; i++) {
            if (vr_service_alive(200)) {
                if (log) log("speaker service started");
                return 2;
            }
        }
        if (attempt == 0) {
            if (log) log("service sent but no PONG, retrying...");
            quit_old_service();
            usleep(1000000);
        }
    }
    if (log) log("service sent but no PONG after retries (continuing anyway)");
    return 2;
}
