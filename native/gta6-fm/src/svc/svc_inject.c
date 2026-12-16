// PS5-Radio: start the speaker service.
// Sends the embedded service ELF to the HEN loader (port 9021) as a standalone process.
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/socket.h>
#include <sys/select.h>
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
    if (s >= FD_SETSIZE) {
        if (log) log("speaker probe: socket descriptor exceeds select limit");
        close(s);
        return 0;
    }
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons(9110);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct vr_hdr p = {{'V', 'R', 'A', 'D'}, 4, 0, 0, 0};
    int ok = 0;
    int sent = 0;
    int last_error = 0;
    for (int elapsed = 0; elapsed < wait_ms && !ok;) {
        int slice_ms = wait_ms - elapsed;
        if (slice_ms > 100) slice_ms = 100;
        elapsed += slice_ms;
        if (sendto(s, &p, sizeof p, 0, (struct sockaddr *)&to, sizeof to) < 0) {
            last_error = errno;
            continue;
        }
        sent++;

        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(s, &readable);
        struct timeval tv = {.tv_sec = slice_ms / 1000,
                             .tv_usec = (slice_ms % 1000) * 1000};
        int ready = select(s + 1, &readable, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno != EINTR) { last_error = errno; break; }
            continue;
        }
        if (ready == 0 || !FD_ISSET(s, &readable)) continue;

        char r[64];
        ssize_t n = recv(s, r, sizeof r - 1, MSG_DONTWAIT);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                last_error = errno;
            continue;
        }
        if (n >= 4 && !memcmp(r, "PONG", 4)) ok = 1;
    }
    close(s);
    if (ok && log) log("speaker probe: received PONG from localhost:9110");
    else if (last_error) {
        errno = last_error;
        log_errno(log, "speaker probe");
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
