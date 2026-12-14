/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "../alsa/pcm_flush.h"

#define PORT 49328u
#define HEADER_BYTES 16u
#define MAX_PAYLOAD (4096u * 4u)

struct server_state {
	int listener;
	int failed;
	int received_pcm;
	pthread_mutex_t lock;
	pthread_cond_t condition;
	int ready;
};

static void signal_ready(struct server_state *state)
{
	pthread_mutex_lock(&state->lock);
	state->ready = 1;
	pthread_cond_signal(&state->condition);
	pthread_mutex_unlock(&state->lock);
}

static uint16_t le16(const uint8_t *p)
{
	return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int recv_all(int fd, uint8_t *buffer, size_t bytes)
{
	size_t received = 0;
	while (received < bytes) {
		const ssize_t count = recv(fd, buffer + received, bytes - received, 0);
		if (count > 0) {
			received += (size_t)count;
			continue;
		}
		if (count < 0 && errno == EINTR)
			continue;
		return -1;
	}
	return 0;
}

static int receive_frame(int fd, uint32_t expected_sequence,
			uint8_t *payload, size_t payload_capacity,
			uint16_t *type, uint32_t *payload_bytes)
{
	uint8_t header[HEADER_BYTES];
	if (recv_all(fd, header, sizeof(header)) != 0 ||
	    memcmp(header, "G6SP", 4) != 0 || le16(header + 4) != 1 ||
	    le32(header + 12) != expected_sequence)
		return -1;
	const uint32_t bytes = le32(header + 8);
	if (bytes > payload_capacity || bytes > MAX_PAYLOAD)
		return -1;
	if (bytes && recv_all(fd, payload, bytes) != 0)
		return -1;
	*type = le16(header + 6);
	*payload_bytes = bytes;
	return 0;
}

static void *server_thread(void *opaque)
{
	struct server_state *state = opaque;
	struct pollfd ready_fd = { .fd = state->listener, .events = POLLIN };
	if (poll(&ready_fd, 1, 5000) <= 0) {
		state->failed = 1;
		pthread_mutex_lock(&state->lock);
		state->ready = 1;
		pthread_cond_signal(&state->condition);
		pthread_mutex_unlock(&state->lock);
		return NULL;
	}
	const int client = accept(state->listener, NULL, NULL);
	if (client < 0) {
		state->failed = 1;
		signal_ready(state);
		return NULL;
	}
	struct timeval timeout = { .tv_sec = 5, .tv_usec = 0 };
	(void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	uint8_t payload[MAX_PAYLOAD];
	uint32_t payload_bytes = 0;
	uint16_t type = 0;
	uint32_t sequence = 1;
	if (receive_frame(client, sequence++, payload, sizeof(payload),
			  &type, &payload_bytes) != 0 || type != 1 ||
	    payload_bytes != 8 || le32(payload) != 44100 ||
	    le16(payload + 4) != 2 || le16(payload + 6) != 1)
		state->failed = 1;
	int saw_resume = 0;
	while (!state->failed && !saw_resume) {
		if (receive_frame(client, sequence++, payload, sizeof(payload),
				  &type, &payload_bytes) != 0 || payload_bytes != 0 ||
		    (type != 3 && type != 4 && type != 5)) {
			state->failed = 1;
			break;
		}
		if (type == 4)
			saw_resume = 1;
	}
	signal_ready(state);
	while (!state->failed && type != 2) {
		if (receive_frame(client, sequence++, payload, sizeof(payload),
				  &type, &payload_bytes) != 0) {
			state->failed = 1;
			break;
		}
		if (type != 2 && ((type != 3 && type != 4 && type != 5) || payload_bytes != 0))
			state->failed = 1;
	}
	if (!state->failed) {
		if (payload_bytes != 512u * 4u) {
			state->failed = 1;
		} else {
			int16_t left = 0;
			int16_t right = 0;
			memcpy(&left, payload, sizeof(left));
			memcpy(&right, payload + 2, sizeof(right));
			if (abs((int)left - 8192) > 2 || abs((int)right + 8192) > 2)
				state->failed = 1;
		}
	}
	state->received_pcm = !state->failed;
	close(client);
	return NULL;
}

static int make_listener(void)
{
	const int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	int reuse = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons(PORT);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    listen(fd, 1) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int main(void)
{
	if (!g6sp_flush_boundary_advances(100u, 200u, 16384u) ||
	    g6sp_flush_boundary_advances(200u, 100u, 16384u) ||
	    !g6sp_flush_boundary_advances(UINT32_MAX - 64u, 32u, 16384u) ||
	    g6sp_flush_boundary_advances(100u, 100u + 16385u, 16384u)) {
		fputs("flush boundary monotonicity check failed\n", stderr);
		return 1;
	}
	struct server_state server = { .listener = make_listener() };
	(void)pthread_mutex_init(&server.lock, NULL);
	(void)pthread_cond_init(&server.condition, NULL);
	if (server.listener < 0) {
		perror("mock PCM listener");
		return 1;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, server_thread, &server) != 0) {
		close(server.listener);
		return 1;
	}

	snd_pcm_t *pcm = NULL;
	int result = snd_pcm_open(&pcm, "gta6fm", SND_PCM_STREAM_PLAYBACK, 0);
	if (result < 0) {
		fprintf(stderr, "snd_pcm_open: %s\n", snd_strerror(result));
		close(server.listener);
		(void)pthread_join(thread, NULL);
		return 1;
	}
	pthread_mutex_lock(&server.lock);
	while (!server.ready)
		pthread_cond_wait(&server.condition, &server.lock);
	pthread_mutex_unlock(&server.lock);
	snd_pcm_hw_params_t *hardware = NULL;
	snd_pcm_sw_params_t *software = NULL;
	const char *stage = "allocate hardware parameters";
	result = snd_pcm_hw_params_malloc(&hardware);
	if (result >= 0) {
		stage = "initialize hardware parameters";
		result = snd_pcm_hw_params_any(pcm, hardware);
	}
	if (result >= 0) {
		stage = "set interleaved access";
		result = snd_pcm_hw_params_set_access(pcm, hardware,
						      SND_PCM_ACCESS_RW_INTERLEAVED);
	}
	if (result >= 0) {
		stage = "set FLOAT_LE format";
		result = snd_pcm_hw_params_set_format(pcm, hardware,
						      SND_PCM_FORMAT_FLOAT_LE);
	}
	if (result >= 0) {
		stage = "set stereo channels";
		result = snd_pcm_hw_params_set_channels(pcm, hardware, 2);
	}
	if (result >= 0) {
		stage = "set 44100 Hz rate";
		result = snd_pcm_hw_params_set_rate(pcm, hardware, 44100, 0);
	}
	if (result >= 0) {
		stage = "commit hardware parameters";
		result = snd_pcm_hw_params(pcm, hardware);
	}
	if (hardware)
		snd_pcm_hw_params_free(hardware);
	if (result < 0) {
		fprintf(stderr, "%s: %s\n", stage, snd_strerror(result));
		snd_pcm_close(pcm);
		close(server.listener);
		(void)pthread_join(thread, NULL);
		return 1;
	}
	result = snd_pcm_sw_params_malloc(&software);
	if (result >= 0)
		result = snd_pcm_sw_params_current(pcm, software);
	if (result >= 0)
		result = snd_pcm_sw_params_set_start_threshold(pcm, software, 1);
	if (result >= 0)
		result = snd_pcm_sw_params_set_avail_min(pcm, software, 1);
	if (result >= 0)
		result = snd_pcm_sw_params(pcm, software);
	if (software)
		snd_pcm_sw_params_free(software);
	if (result >= 0)
		result = snd_pcm_prepare(pcm);
	if (result < 0) {
		fprintf(stderr, "software setup: %s\n", snd_strerror(result));
		snd_pcm_close(pcm);
		close(server.listener);
		(void)pthread_join(thread, NULL);
		return 1;
	}
	float samples[512u * 2u];
	for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i)
		samples[i] = (i & 1u) ? -0.25f : 0.25f;
	const snd_pcm_sframes_t written = snd_pcm_writei(pcm, samples, 512);
	if (written != 512) {
		fprintf(stderr, "snd_pcm_writei accepted %ld frames\n", (long)written);
		result = 1;
	} else {
		result = 0;
	}
	(void)snd_pcm_drain(pcm);
	snd_pcm_close(pcm);
	close(server.listener);
	(void)pthread_join(thread, NULL);
	pthread_cond_destroy(&server.condition);
	pthread_mutex_destroy(&server.lock);
	if (result || server.failed || !server.received_pcm) {
		fprintf(stderr, "loopback PCM mock validation failed\n");
		return 1;
	}
	puts("Soloist ALSA PCM loopback mock passed");
	return 0;
}
