// VI-Patch radio: internet radio stream support (HTTP / Icecast / Shoutcast MP3 streams).
// A recv thread fills a ring buffer (stripping ICY metadata); dr_mp3's read callback consumes it.
// HTTP only — no TLS. Put direct stream URLs in /data/vi-patch/radio/stations.txt.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>
#include "../third_party/dr_mp3.h"
#include "stream.h"

#define RBUF_SIZE   (128 * 1024)
#define HDR_MAX     4096
#define RECV_CHUNK  4096
#define PREBUF      4096
#define OPEN_TIMEOUT_MS 10000
#define DNS_TIMEOUT_MS  3000
#define STREAM_TIMEOUT_SEC 10
#ifdef MSG_NOSIGNAL
#define STREAM_SEND_FLAGS MSG_NOSIGNAL
#else
#define STREAM_SEND_FLAGS 0
#endif

struct vr_stream {
    int sock;
    drmp3 mp3;
    unsigned ch;
    int icy_metaint;
    int icy_count;
    uint8_t rbuf[RBUF_SIZE];
    int rhead, rtail;
    pthread_mutex_t rmx;
    pthread_cond_t  rcv;
    pthread_t thr;
    atomic_int alive;
    int started;             /* owned by the caller; join every created thread */
    int mutex_ready;
    int cond_ready;
    int initializing;        /* set/read only by the decoder caller */
    int64_t open_deadline_ms;
    char title[256];
};

// ---- ring buffer (caller holds rmx) ----

static int rb_avail(vr_stream *s) {
    return (s->rhead - s->rtail + RBUF_SIZE) % RBUF_SIZE;
}

static int rb_space(vr_stream *s) {
    return RBUF_SIZE - 1 - rb_avail(s);
}

static void rb_write(vr_stream *s, const uint8_t *data, int n) {
    for (int i = 0; i < n; i++) {
        s->rbuf[s->rhead] = data[i];
        s->rhead = (s->rhead + 1) % RBUF_SIZE;
    }
}

static int rb_read_locked(vr_stream *s, uint8_t *out, int n) {
    int have = rb_avail(s);
    if (n > have) n = have;
    for (int i = 0; i < n; i++) {
        out[i] = s->rbuf[s->rtail];
        s->rtail = (s->rtail + 1) % RBUF_SIZE;
    }
    return n;
}

// ---- URL parsing ----

static int64_t monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Returns 1 when ready, 0 on deadline, and -1 on an unrecoverable error. */
static int wait_fd_until(int fd, int writing, int64_t deadline_ms) {
    if (fd < 0 || fd >= FD_SETSIZE) return -1;
    for (;;) {
        const int64_t now = monotonic_ms();
        if (now < 0) return -1;
        const int64_t left = deadline_ms - now;
        if (left <= 0) return 0;
        fd_set readfds, writefds;
        FD_ZERO(&readfds);
        FD_ZERO(&writefds);
        if (writing) FD_SET(fd, &writefds); else FD_SET(fd, &readfds);
        struct timeval tv = {
            .tv_sec = (long)(left / 1000),
            .tv_usec = (long)((left % 1000) * 1000)
        };
        const int rc = select(fd + 1, writing ? NULL : &readfds,
                              writing ? &writefds : NULL, NULL, &tv);
        if (rc > 0) return 1;
        if (rc == 0) return 0;
        if (errno != EINTR) return -1;
    }
}

static int dns_skip_name(const uint8_t *packet, size_t packet_size, size_t *offset) {
    for (unsigned labels = 0; labels < 128; labels++) {
        if (*offset >= packet_size) return -1;
        const uint8_t label = packet[*offset];
        if (label == 0) { (*offset)++; return 0; }
        if ((label & 0xC0) == 0xC0) {
            if (*offset + 1 >= packet_size) return -1;
            *offset += 2;
            return 0;
        }
        if ((label & 0xC0) != 0 || label > 63 ||
            (size_t)label > packet_size - *offset - 1) return -1;
        *offset += (size_t)label + 1;
    }
    return -1;
}

static int parse_url(const char *url, char *host, int hsz, int *port, char *path, int psz) {
    if (!url || !host || hsz < 2 || !port || !path || psz < 2 ||
        strncmp(url, "http://", 7)) return -1;
    const char *h = url + 7;
    const char *authority_end = strpbrk(h, "/?#");
    if (!authority_end) authority_end = h + strlen(h);
    const char *colon = memchr(h, ':', (size_t)(authority_end - h));
    const char *host_end = colon ? colon : authority_end;
    const size_t host_len = (size_t)(host_end - h);
    if (!host_len || host_len >= (size_t)hsz) return -1;
    memcpy(host, h, host_len);
    host[host_len] = 0;
    *port = 80;
    if (colon) {
        if (colon + 1 == authority_end) return -1;
        unsigned value = 0;
        for (const char *p = colon + 1; p < authority_end; p++) {
            if (*p < '0' || *p > '9') return -1;
            const unsigned digit = (unsigned)(*p - '0');
            if (value > (65535u - digit) / 10u) return -1;
            value = value * 10u + digit;
        }
        if (!value) return -1;
        *port = (int)value;
    }
    if (!authority_end[0]) snprintf(path, psz, "/");
    else if (authority_end[0] == '/') snprintf(path, psz, "%s", authority_end);
    else snprintf(path, psz, "/%s", authority_end);
    return 0;
}

// ---- raw DNS resolver (UDP to 8.8.8.8:53, no sceNet/getaddrinfo) ----

static uint32_t dns_resolve(const char *host, int64_t deadline_ms) {
    uint8_t pkt[512];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0xAB; pkt[1] = 0xCD;
    pkt[2] = 0x01; pkt[3] = 0x00;
    pkt[4] = 0x00; pkt[5] = 0x01;

    int off = 12;
    size_t name_bytes = 0;
    const char *p = host;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        if (len <= 0 || len > 63 || name_bytes + (size_t)len + 1 > 254 ||
            off + 1 + len > 500) return INADDR_NONE;
        name_bytes += (size_t)len + 1;
        pkt[off++] = (uint8_t)len;
        memcpy(pkt + off, p, len);
        off += len;
        p += len + (dot ? 1 : 0);
    }
    pkt[off++] = 0;
    pkt[off++] = 0; pkt[off++] = 1;
    pkt[off++] = 0; pkt[off++] = 1;

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return INADDR_NONE;
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(s);
        return INADDR_NONE;
    }

    struct sockaddr_in dns;
    memset(&dns, 0, sizeof dns);
    dns.sin_family = AF_INET;
    dns.sin_port = htons(53);
    dns.sin_addr.s_addr = inet_addr("8.8.8.8");

    if (sendto(s, pkt, off, 0, (struct sockaddr *)&dns, sizeof dns) != off) {
        close(s);
        return INADDR_NONE;
    }

    uint8_t resp[512];
    int64_t dns_deadline = monotonic_ms();
    if (dns_deadline < 0) { close(s); return INADDR_NONE; }
    dns_deadline += DNS_TIMEOUT_MS;
    if (dns_deadline > deadline_ms) dns_deadline = deadline_ms;
    int ready = wait_fd_until(s, 0, dns_deadline);
    ssize_t n = ready > 0 ? recv(s, resp, sizeof resp, 0) : -1;
    close(s);
    if (n < 12 || resp[0] != 0xAB || resp[1] != 0xCD ||
        !(resp[2] & 0x80) || (resp[3] & 0x0F) != 0) return INADDR_NONE;

    const int qdcount = (resp[4] << 8) | resp[5];
    int ancount = (resp[6] << 8) | resp[7];
    if (qdcount < 1 || ancount == 0) return INADDR_NONE;

    size_t pos = 12;
    for (int i = 0; i < qdcount; i++) {
        if (dns_skip_name(resp, (size_t)n, &pos) != 0 || pos > (size_t)n ||
            (size_t)n - pos < 4) return INADDR_NONE;
        pos += 4;
    }
    for (int i = 0; i < ancount; i++) {
        if (dns_skip_name(resp, (size_t)n, &pos) != 0 || pos > (size_t)n ||
            (size_t)n - pos < 10) return INADDR_NONE;
        const int rtype = (resp[pos] << 8) | resp[pos + 1];
        const int rclass = (resp[pos + 2] << 8) | resp[pos + 3];
        const size_t rdlen = (size_t)((resp[pos + 8] << 8) | resp[pos + 9]);
        pos += 10;
        if (rdlen > (size_t)n - pos) return INADDR_NONE;
        if (rtype == 1 && rclass == 1 && rdlen == 4) {
            uint32_t ip;
            memcpy(&ip, resp + pos, 4);
            return ip == INADDR_NONE ? INADDR_NONE : ip;
        }
        pos += rdlen;
    }
    return INADDR_NONE;
}

// ---- TCP connect (raw DNS + inet_addr fallback) ----

static int tcp_connect(const char *host, int port, int64_t deadline_ms) {
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = inet_addr(host);
    if (sa.sin_addr.s_addr == INADDR_NONE)
        sa.sin_addr.s_addr = dns_resolve(host, deadline_ms);
    if (sa.sin_addr.s_addr == INADDR_NONE) return -1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
#ifdef SO_NOSIGPIPE
    int no_sigpipe = 1;
    if (setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof no_sigpipe) != 0) {
        close(s);
        return -1;
    }
#endif
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(s);
        return -1;
    }
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) != 0) {
        if (errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EALREADY && errno != EINTR) {
            close(s);
            return -1;
        }
        const int ready = wait_fd_until(s, 1, deadline_ms);
        if (ready <= 0) { close(s); return -1; }
        int error = 0;
        socklen_t error_size = sizeof error;
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &error_size) != 0 || error) {
            close(s);
            return -1;
        }
    }
    return s;
}

// ---- blocking recv of exactly n bytes ----

static int recv_exact(int sock, void *buf, int n) {
    uint8_t *p = buf;
    while (n > 0) {
        ssize_t r = recv(sock, p, n, 0);
        if (r <= 0) return -1;
        p += (int)r; n -= (int)r;
    }
    return 0;
}

// ---- HTTP request + response header parsing ----

static int http_handshake(int sock, const char *host, const char *path,
                          int *metaint, char *station, int ssz, int64_t deadline_ms) {
    char req[1024];
    int n = snprintf(req, sizeof req,
        "GET %s HTTP/1.0\r\n"
        "Host: %s\r\n"
        "User-Agent: VI-Patch/1.0\r\n"
        "Icy-MetaData: 1\r\n"
        "Accept: */*\r\n"
        "Connection: close\r\n"
        "\r\n", path, host);
    if (n <= 0 || n >= (int)sizeof req) return -1;
    int sent = 0;
    while (sent < n) {
        const int ready = wait_fd_until(sock, 1, deadline_ms);
        if (ready <= 0) return -1;
        ssize_t count = send(sock, req + sent, (size_t)(n - sent), STREAM_SEND_FLAGS);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) return -1;
        sent += (int)count;
    }

    char hdr[HDR_MAX];
    int hn = 0;
    *metaint = 0;
    station[0] = 0;
    while (hn < HDR_MAX - 1) {
        const int ready = wait_fd_until(sock, 0, deadline_ms);
        if (ready <= 0) return -1;
        ssize_t r = recv(sock, hdr + hn, 1, 0);
        if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (r <= 0) return -1;
        hn++;
        if (hn >= 4 && !memcmp(hdr + hn - 4, "\r\n\r\n", 4)) break;
    }
    hdr[hn] = 0;

    if (strncmp(hdr, "ICY 200", 7) && strncmp(hdr, "HTTP/1.0 200", 12) &&
        strncmp(hdr, "HTTP/1.1 200", 12))
        return -1;

    for (char *line = strchr(hdr, '\n'); line && *++line && *line != '\r';
         line = strchr(line, '\n')) {
        if (!strncasecmp(line, "icy-metaint:", 12))
            *metaint = atoi(line + 12);
        else if (!strncasecmp(line, "icy-name:", 9)) {
            const char *v = line + 9;
            while (*v == ' ') v++;
            const char *end = strpbrk(v, "\r\n");
            int len = end ? (int)(end - v) : (int)strlen(v);
            if (len >= ssz) len = ssz - 1;
            memcpy(station, v, len); station[len] = 0;
        }
    }
    return 0;
}

// ---- ICY metadata -> title ----

static void parse_icy_meta(vr_stream *s, const uint8_t *meta, int len) {
    (void)len;
    const char *st = strstr((const char *)meta, "StreamTitle='");
    if (!st) return;
    st += 13;
    const char *end = strchr(st, '\'');
    if (!end || end <= st) return;
    int tl = (int)(end - st);
    if (tl >= (int)sizeof s->title) tl = (int)sizeof s->title - 1;
    pthread_mutex_lock(&s->rmx);
    memcpy(s->title, st, tl);
    s->title[tl] = 0;
    pthread_mutex_unlock(&s->rmx);
}

// ---- recv thread ----

static void *recv_thread(void *arg) {
    vr_stream *s = arg;
    uint8_t tmp[RECV_CHUNK];

    while (atomic_load_explicit(&s->alive, memory_order_acquire)) {
        int chunk = RECV_CHUNK;

        if (s->icy_metaint > 0) {
            int remain = s->icy_metaint - s->icy_count;
            if (remain <= 0) {
                uint8_t mlen;
                if (recv_exact(s->sock, &mlen, 1)) { atomic_store(&s->alive, 0); break; }
                if (mlen > 0) {
                    int ml = (int)mlen * 16;
                    uint8_t mb[4080 + 1];
                    if (ml > (int)sizeof mb - 1) ml = (int)sizeof mb - 1;
                    if (recv_exact(s->sock, mb, ml)) { atomic_store(&s->alive, 0); break; }
                    mb[ml] = 0;
                    parse_icy_meta(s, mb, ml);
                }
                s->icy_count = 0;
                remain = s->icy_metaint;
            }
            if (chunk > remain) chunk = remain;
        }

        pthread_mutex_lock(&s->rmx);
        while (rb_space(s) < chunk && atomic_load_explicit(&s->alive, memory_order_acquire)) {
            pthread_mutex_unlock(&s->rmx);
            usleep(10000);
            pthread_mutex_lock(&s->rmx);
        }
        pthread_mutex_unlock(&s->rmx);
        if (!atomic_load_explicit(&s->alive, memory_order_acquire)) break;

        ssize_t r = recv(s->sock, tmp, chunk, 0);
        if (r <= 0) { atomic_store(&s->alive, 0); break; }
        if (s->icy_metaint > 0) s->icy_count += (int)r;

        pthread_mutex_lock(&s->rmx);
        rb_write(s, tmp, (int)r);
        pthread_cond_signal(&s->rcv);
        pthread_mutex_unlock(&s->rmx);
    }

    pthread_mutex_lock(&s->rmx);
    pthread_cond_signal(&s->rcv);
    pthread_mutex_unlock(&s->rmx);
    return NULL;
}

// ---- dr_mp3 callbacks ----

static size_t mp3_read_cb(void *ud, void *out, size_t bytes) {
    vr_stream *s = ud;
    size_t total = 0;
    uint8_t *p = out;
    const int64_t start = monotonic_ms();
    if (start < 0) return 0;
    const int64_t wait_deadline = s->initializing
        ? s->open_deadline_ms : start + 5000;
    while (total < bytes) {
        pthread_mutex_lock(&s->rmx);
        while (rb_avail(s) == 0 && atomic_load_explicit(&s->alive, memory_order_acquire)) {
            const int64_t now = monotonic_ms();
            if (now < 0 || now >= wait_deadline) {
                pthread_mutex_unlock(&s->rmx);
                return total;
            }
            const int64_t left = wait_deadline - now;
            const long wait_ms = left < 250 ? (long)left : 250;
            struct timespec ts;
            if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
                pthread_mutex_unlock(&s->rmx);
                return total;
            }
            ts.tv_sec += wait_ms / 1000;
            ts.tv_nsec += (wait_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            const int wait_result = pthread_cond_timedwait(&s->rcv, &s->rmx, &ts);
            if (wait_result != 0 && wait_result != ETIMEDOUT) {
                pthread_mutex_unlock(&s->rmx);
                return total;
            }
        }
        int n = rb_read_locked(s, p + total, (int)(bytes - total));
        pthread_mutex_unlock(&s->rmx);
        if (n <= 0 && !atomic_load_explicit(&s->alive, memory_order_acquire)) break;
        total += (size_t)n;
    }
    return total;
}

// seek and tell are NULL — dr_mp3 skips trailing-tag scanning for non-seekable streams

// ---- public API ----

int vr_is_stream(const char *path) {
    return path && (!strncmp(path, "http://", 7) || !strncmp(path, "https://", 8));
}

static void stream_release(vr_stream *s, int mp3_ready) {
    if (!s) return;
    atomic_store_explicit(&s->alive, 0, memory_order_release);
    if (s->sock >= 0) (void)shutdown(s->sock, SHUT_RDWR);
    if (s->mutex_ready && s->cond_ready) {
        pthread_mutex_lock(&s->rmx);
        pthread_cond_signal(&s->rcv);
        pthread_mutex_unlock(&s->rmx);
    }
    if (s->started) {
        pthread_join(s->thr, NULL);
        s->started = 0;
    }
    if (mp3_ready) drmp3_uninit(&s->mp3);
    if (s->sock >= 0) close(s->sock);
    if (s->cond_ready) pthread_cond_destroy(&s->rcv);
    if (s->mutex_ready) pthread_mutex_destroy(&s->rmx);
    free(s);
}

vr_stream *vr_stream_open(const char *url, unsigned *rate, unsigned *ch,
                           char *title_out, size_t title_sz) {
    if (!rate || !ch) return NULL;
    char host[256], path[512];
    int port;
    if (parse_url(url, host, sizeof host, &port, path, sizeof path))
        return NULL;

    const int64_t started_ms = monotonic_ms();
    if (started_ms < 0) return NULL;
    const int64_t deadline_ms = started_ms + OPEN_TIMEOUT_MS;
    int sock = tcp_connect(host, port, deadline_ms);
    if (sock < 0) return NULL;

    int metaint;
    char station[256];
    if (http_handshake(sock, host, path, &metaint, station, sizeof station, deadline_ms)) {
        close(sock); return NULL;
    }

    int sock_flags = fcntl(sock, F_GETFL, 0);
    if (sock_flags < 0 || fcntl(sock, F_SETFL, sock_flags & ~O_NONBLOCK) < 0) {
        close(sock);
        return NULL;
    }

    struct timeval tv = { .tv_sec = STREAM_TIMEOUT_SEC, .tv_usec = 0 };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0) {
        close(sock);
        return NULL;
    }

    vr_stream *s = calloc(1, sizeof *s);
    if (!s) { close(sock); return NULL; }

    s->sock = sock;
    s->icy_metaint = metaint;
    s->initializing = 1;
    s->open_deadline_ms = deadline_ms;
    atomic_init(&s->alive, 1);
    if (pthread_mutex_init(&s->rmx, NULL) != 0) {
        close(sock);
        free(s);
        return NULL;
    }
    s->mutex_ready = 1;
    if (pthread_cond_init(&s->rcv, NULL) != 0) {
        stream_release(s, 0);
        return NULL;
    }
    s->cond_ready = 1;

    snprintf(s->title, sizeof s->title, "%s", station[0] ? station : host);

    if (title_out && title_sz)
        snprintf(title_out, title_sz, "%s", s->title);

    if (pthread_create(&s->thr, NULL, recv_thread, s) != 0) {
        stream_release(s, 0);
        return NULL;
    }
    s->started = 1;

    int prebuffered = 0;
    for (;;) {
        pthread_mutex_lock(&s->rmx);
        int have = rb_avail(s);
        pthread_mutex_unlock(&s->rmx);
        if (have >= PREBUF || (!atomic_load_explicit(&s->alive, memory_order_acquire) && have > 0)) {
            prebuffered = 1;
            break;
        }
        const int64_t now = monotonic_ms();
        if (now < 0 || now >= deadline_ms ||
            !atomic_load_explicit(&s->alive, memory_order_acquire)) break;
        usleep(20000);
    }
    if (!prebuffered) {
        stream_release(s, 0);
        return NULL;
    }

    if (!drmp3_init(&s->mp3, mp3_read_cb, NULL, NULL, NULL, s, NULL)) {
        stream_release(s, 0);
        return NULL;
    }
    s->initializing = 0;

    *rate = s->mp3.sampleRate;
    *ch = s->mp3.channels;
    s->ch = s->mp3.channels;
    return s;
}

long vr_stream_read(vr_stream *s, int16_t *buf, long frames) {
    if (!s || !buf || frames <= 0) return 0;
    return (long)drmp3_read_pcm_frames_s16(&s->mp3, (drmp3_uint64)frames, buf);
}

void vr_stream_copy_title(vr_stream *s, char *out, size_t out_size) {
    if (!out || !out_size) return;
    out[0] = 0;
    if (!s) return;
    pthread_mutex_lock(&s->rmx);
    snprintf(out, out_size, "%s", s->title);
    pthread_mutex_unlock(&s->rmx);
}

int vr_stream_alive(vr_stream *s) {
    return s && atomic_load_explicit(&s->alive, memory_order_acquire);
}

void vr_stream_close(vr_stream *s) {
    stream_release(s, 1);
}
