/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include <stddef.h>
#include <poll.h>
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <alsa/pcm_ioplug.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "pcm_flush.h"

#define G6SP_HEADER_BYTES 16u
#define G6SP_FORMAT_BYTES 8u
#define G6SP_RING_FRAMES 16384u
#define G6SP_RING_MASK (G6SP_RING_FRAMES - 1u)
#define G6SP_SEND_FRAMES 1024u
#define G6SP_MAX_PACKET (G6SP_HEADER_BYTES + G6SP_SEND_FRAMES * 4u)
#define G6SP_PORT 49328u

_Static_assert((G6SP_RING_FRAMES & G6SP_RING_MASK) == 0,
	       "PCM ring size must be a power of two");

enum g6sp_type {
	G6SP_FORMAT = 1,
	G6SP_PCM = 2,
	G6SP_PAUSE = 3,
	G6SP_RESUME = 4,
	G6SP_FLUSH = 5
};

struct gta6fm_pcm {
	snd_pcm_ioplug_t io;
	uint8_t *ring;
	int space_fd;
	pthread_t worker;
	bool worker_started;
	atomic_bool stopping;
	atomic_bool paused;
	atomic_bool connected;
	atomic_uint write_frame;
	atomic_uint read_frame;
	atomic_uint flush_boundary;
	atomic_uint flush_epoch;
	atomic_uint_fast64_t completed_frames;
	atomic_uint_fast64_t pointer_base;
};

static void store_le16(uint8_t *dst, uint16_t value)
{
	dst[0] = (uint8_t)value;
	dst[1] = (uint8_t)(value >> 8);
}

static void store_le32(uint8_t *dst, uint32_t value)
{
	dst[0] = (uint8_t)value;
	dst[1] = (uint8_t)(value >> 8);
	dst[2] = (uint8_t)(value >> 16);
	dst[3] = (uint8_t)(value >> 24);
}

static void make_header(uint8_t *dst, uint16_t type, uint32_t payload_bytes,
			uint32_t sequence)
{
	dst[0] = 'G';
	dst[1] = '6';
	dst[2] = 'S';
	dst[3] = 'P';
	store_le16(dst + 4, 1);
	store_le16(dst + 6, type);
	store_le32(dst + 8, payload_bytes);
	store_le32(dst + 12, sequence);
}

static bool wait_fd(int fd, short events, const atomic_bool *stopping)
{
	struct pollfd pfd = { .fd = fd, .events = events, .revents = 0 };
	while (!atomic_load_explicit(stopping, memory_order_acquire)) {
		const int result = poll(&pfd, 1, 100);
		if (result > 0) {
			if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
				return false;
			if (pfd.revents & events)
				return true;
		} else if (result < 0 && errno != EINTR) {
			return false;
		}
	}
	return false;
}

static bool send_all(int fd, const uint8_t *data, size_t bytes,
		     const atomic_bool *stopping)
{
	size_t sent = 0;
	while (sent < bytes &&
	       !atomic_load_explicit(stopping, memory_order_acquire)) {
		const ssize_t count = send(fd, data + sent, bytes - sent,
					  MSG_NOSIGNAL | MSG_DONTWAIT);
		if (count > 0) {
			sent += (size_t)count;
			continue;
		}
		if (count < 0 && errno == EINTR)
			continue;
		if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (wait_fd(fd, POLLOUT, stopping))
				continue;
		}
		return false;
	}
	return sent == bytes;
}

static bool send_control(int fd, uint16_t type, uint32_t *sequence,
			 const atomic_bool *stopping)
{
	uint8_t frame[G6SP_HEADER_BYTES];
	make_header(frame, type, 0, ++*sequence);
	return send_all(fd, frame, sizeof(frame), stopping);
}

static bool send_format(int fd, uint32_t *sequence,
			const atomic_bool *stopping)
{
	uint8_t frame[G6SP_HEADER_BYTES + G6SP_FORMAT_BYTES];
	make_header(frame, G6SP_FORMAT, G6SP_FORMAT_BYTES, ++*sequence);
	store_le32(frame + G6SP_HEADER_BYTES, 44100);
	store_le16(frame + G6SP_HEADER_BYTES + 4, 2);
	store_le16(frame + G6SP_HEADER_BYTES + 6, 1); /* S16LE */
	return send_all(fd, frame, sizeof(frame), stopping);
}

static bool send_pcm(int fd, uint8_t *frame, const uint8_t *samples,
		     uint32_t frames, uint32_t *sequence,
		     const atomic_bool *stopping)
{
	const uint32_t payload_bytes = frames * 4u;
	make_header(frame, G6SP_PCM, payload_bytes, ++*sequence);
	memcpy(frame + G6SP_HEADER_BYTES, samples, payload_bytes);
	return send_all(fd, frame, G6SP_HEADER_BYTES + payload_bytes, stopping);
}

static int connect_daemon(const atomic_bool *stopping)
{
	const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	const int old_flags = fcntl(fd, F_GETFL, 0);
	if (old_flags < 0 || fcntl(fd, F_SETFL, old_flags | O_NONBLOCK) < 0) {
		close(fd);
		return -1;
	}

	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons(G6SP_PORT);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0)
		return fd;
	if (errno != EINPROGRESS || !wait_fd(fd, POLLOUT, stopping)) {
		close(fd);
		return -1;
	}
	int socket_error = 0;
	socklen_t error_size = sizeof(socket_error);
	if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_size) < 0 ||
	    socket_error != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void signal_writer(struct gta6fm_pcm *pcm)
{
	const uint64_t one = 1;
	if (pcm->space_fd < 0)
		return;
	for (unsigned retry = 0; retry < 2; ++retry) {
		const ssize_t written = write(pcm->space_fd, &one, sizeof(one));
		if (written == (ssize_t)sizeof(one) ||
		    (written < 0 && errno == EAGAIN))
			return;
		if (written < 0 && errno == EINTR)
			continue;
		return;
	}
}

static void sleep_ms(long milliseconds)
{
	const struct timespec delay = {
		.tv_sec = milliseconds / 1000,
		.tv_nsec = (milliseconds % 1000) * 1000000L
	};
	(void)nanosleep(&delay, NULL);
}

static void account_skipped(struct gta6fm_pcm *pcm, uint32_t *read_frame,
			    uint32_t boundary)
{
	if (!g6sp_flush_boundary_advances(*read_frame, boundary,
					 G6SP_RING_FRAMES))
		return;
	*read_frame = boundary;
	atomic_store_explicit(&pcm->read_frame, boundary,
			      memory_order_release);
	signal_writer(pcm);
}

static void *network_worker(void *opaque)
{
	struct gta6fm_pcm *pcm = opaque;
	uint8_t packet[G6SP_MAX_PACKET];
	uint8_t samples[G6SP_SEND_FRAMES * 4u];
	int fd = -1;
	uint32_t sequence = 0;
	uint32_t read_frame = 0;
	uint32_t seen_flush_epoch = 0;
	int last_pause_state = -1;

	while (!atomic_load_explicit(&pcm->stopping, memory_order_acquire)) {
		if (fd < 0) {
			fd = connect_daemon(&pcm->stopping);
			if (fd < 0) {
				sleep_ms(250);
				continue;
			}
			sequence = 0;
			const uint32_t write_frame = atomic_load_explicit(
				&pcm->write_frame, memory_order_acquire);
			account_skipped(pcm, &read_frame, write_frame);
			seen_flush_epoch = atomic_load_explicit(
				&pcm->flush_epoch, memory_order_acquire);
			atomic_store_explicit(&pcm->connected, true,
					      memory_order_release);
			const int paused = atomic_load_explicit(&pcm->paused,
							 memory_order_acquire) ? 1 : 0;
			if (!send_format(fd, &sequence, &pcm->stopping) ||
			    !send_control(fd, G6SP_FLUSH, &sequence, &pcm->stopping) ||
			    !send_control(fd, paused ? G6SP_PAUSE : G6SP_RESUME,
					  &sequence, &pcm->stopping)) {
				close(fd);
				fd = -1;
				atomic_store_explicit(&pcm->connected, false,
						      memory_order_release);
				continue;
			}
			last_pause_state = paused;
		}

		const uint32_t flush_epoch = atomic_load_explicit(
			&pcm->flush_epoch, memory_order_acquire);
		if (flush_epoch != seen_flush_epoch) {
			const uint32_t boundary = atomic_load_explicit(
				&pcm->flush_boundary, memory_order_acquire);
			account_skipped(pcm, &read_frame, boundary);
			if (!send_control(fd, G6SP_FLUSH, &sequence,
				  &pcm->stopping))
				goto reconnect;
			seen_flush_epoch = flush_epoch;
		}

		const int paused = atomic_load_explicit(&pcm->paused,
							 memory_order_acquire) ? 1 : 0;
		if (paused != last_pause_state) {
			if (!send_control(fd, paused ? G6SP_PAUSE : G6SP_RESUME,
				  &sequence, &pcm->stopping))
				goto reconnect;
			last_pause_state = paused;
		}
		if (paused) {
			sleep_ms(5);
			continue;
		}

		const uint32_t write_frame = atomic_load_explicit(
			&pcm->write_frame, memory_order_acquire);
		const uint32_t available = write_frame - read_frame;
		if (available == 0) {
			sleep_ms(5);
			continue;
		}
		const uint32_t frames = available < G6SP_SEND_FRAMES
			? available : G6SP_SEND_FRAMES;
		for (uint32_t i = 0; i < frames; ++i) {
			const uint32_t slot = (read_frame + i) & G6SP_RING_MASK;
			memcpy(samples + (size_t)i * 4u,
			       pcm->ring + (size_t)slot * 4u, 4u);
		}
		if (!send_pcm(fd, packet, samples, frames, &sequence,
			      &pcm->stopping))
			goto reconnect;
		read_frame += frames;
		atomic_store_explicit(&pcm->read_frame, read_frame,
				      memory_order_release);
		atomic_fetch_add_explicit(&pcm->completed_frames, frames,
				  memory_order_relaxed);
		signal_writer(pcm);
		continue;

reconnect:
		close(fd);
		fd = -1;
		last_pause_state = -1;
		atomic_store_explicit(&pcm->connected, false,
				      memory_order_release);
	}

	if (fd >= 0)
		close(fd);
	atomic_store_explicit(&pcm->connected, false, memory_order_release);
	return NULL;
}

static struct gta6fm_pcm *private_pcm(snd_pcm_ioplug_t *io)
{
	return io ? (struct gta6fm_pcm *)io->private_data : NULL;
}

static void request_flush(struct gta6fm_pcm *pcm)
{
	const uint32_t boundary = atomic_load_explicit(&pcm->write_frame,
							 memory_order_acquire);
	atomic_store_explicit(&pcm->flush_boundary, boundary,
				      memory_order_relaxed);
	atomic_fetch_add_explicit(&pcm->flush_epoch, 1u, memory_order_release);
	signal_writer(pcm);
}

static int pcm_start(snd_pcm_ioplug_t *io)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm)
		return -EINVAL;
	atomic_store_explicit(&pcm->paused, false, memory_order_release);
	signal_writer(pcm);
	return 0;
}

static int pcm_stop(snd_pcm_ioplug_t *io)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm)
		return -EINVAL;
	atomic_store_explicit(&pcm->paused, true, memory_order_release);
	request_flush(pcm);
	return 0;
}

static snd_pcm_sframes_t pcm_pointer(snd_pcm_ioplug_t *io)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm || io->buffer_size == 0)
		return 0;
	const uint64_t completed = atomic_load_explicit(
		&pcm->completed_frames, memory_order_acquire);
	const uint64_t base = atomic_load_explicit(&pcm->pointer_base,
						 memory_order_acquire);
	return (snd_pcm_sframes_t)((completed - base) % io->buffer_size);
}

static snd_pcm_sframes_t pcm_transfer(snd_pcm_ioplug_t *io,
				      const snd_pcm_channel_area_t *areas,
				      snd_pcm_uframes_t offset,
				      snd_pcm_uframes_t size)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm || !areas || io->channels != 2 ||
	    io->format != SND_PCM_FORMAT_S16_LE || size == 0)
		return -EINVAL;
	const bool preroll = io->state == SND_PCM_STATE_PREPARED;
	if ((atomic_load_explicit(&pcm->paused, memory_order_acquire) && !preroll) ||
	    !atomic_load_explicit(&pcm->connected, memory_order_acquire)) {
		atomic_fetch_add_explicit(&pcm->completed_frames, size,
				  memory_order_relaxed);
		return (snd_pcm_sframes_t)size;
	}
	for (unsigned channel = 0; channel < 2; ++channel) {
		if (!areas[channel].addr || (areas[channel].first & 7u) != 0 ||
		    (areas[channel].step & 7u) != 0 || areas[channel].step < 16u)
			return -EINVAL;
	}

	const uint32_t write_frame = atomic_load_explicit(&pcm->write_frame,
							 memory_order_relaxed);
	const uint32_t read_frame = atomic_load_explicit(&pcm->read_frame,
							memory_order_acquire);
	const uint32_t queued = write_frame - read_frame;
	if (queued > G6SP_RING_FRAMES)
		return -EIO;
	const uint32_t room = G6SP_RING_FRAMES - queued;
	const snd_pcm_uframes_t copied = size < room ? size : room;
	for (snd_pcm_uframes_t frame = 0; frame < copied; ++frame) {
		const uint32_t slot = (write_frame + (uint32_t)frame) & G6SP_RING_MASK;
		for (unsigned channel = 0; channel < 2; ++channel) {
			const size_t bit = areas[channel].first +
				(size_t)(offset + frame) * areas[channel].step;
			const uint8_t *src = (const uint8_t *)areas[channel].addr + bit / 8u;
			memcpy(pcm->ring + (size_t)slot * 4u + channel * 2u, src, 2u);
		}
	}
	if (copied != 0) {
		atomic_store_explicit(&pcm->write_frame,
				      write_frame + (uint32_t)copied,
				      memory_order_release);
	}
	if (copied < size) {
		/* Return the accepted prefix; ALSA retries after the worker frees room. */
		if (copied == 0)
			return -EAGAIN;
	}
	return (snd_pcm_sframes_t)copied;
}

static int pcm_prepare(snd_pcm_ioplug_t *io)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm)
		return -EINVAL;
	atomic_store_explicit(&pcm->paused, true, memory_order_release);
	atomic_store_explicit(&pcm->pointer_base,
			     atomic_load_explicit(&pcm->completed_frames,
					  memory_order_acquire),
			     memory_order_release);
	request_flush(pcm);
	return 0;
}

static int pcm_pause(snd_pcm_ioplug_t *io, int enable)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm)
		return -EINVAL;
	atomic_store_explicit(&pcm->paused, enable != 0, memory_order_release);
	if (enable)
		request_flush(pcm);
	else
		signal_writer(pcm);
	return 0;
}

static int pcm_resume(snd_pcm_ioplug_t *io)
{
	return pcm_pause(io, 0);
}

static int pcm_poll_count(snd_pcm_ioplug_t *io)
{
	return private_pcm(io) ? 1 : -EINVAL;
}

static int pcm_poll_descriptors(snd_pcm_ioplug_t *io, struct pollfd *pfds,
				unsigned int space)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm || !pfds || space < 1)
		return -EINVAL;
	pfds[0].fd = pcm->space_fd;
	pfds[0].events = POLLIN;
	pfds[0].revents = 0;
	return 1;
}

static int pcm_poll_revents(snd_pcm_ioplug_t *io, struct pollfd *pfds,
			    unsigned int nfds, unsigned short *revents)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm || !pfds || nfds < 1 || !revents)
		return -EINVAL;
	*revents = 0;
	if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
		*revents = POLLERR;
		return 0;
	}
	if (pfds[0].revents & POLLIN) {
		uint64_t value;
		ssize_t consumed;
		do {
			consumed = read(pcm->space_fd, &value, sizeof(value));
		} while (consumed == (ssize_t)sizeof(value));
	}
	const uint32_t write_frame = atomic_load_explicit(&pcm->write_frame,
							 memory_order_acquire);
	const uint32_t read_frame = atomic_load_explicit(&pcm->read_frame,
							memory_order_acquire);
	if (write_frame - read_frame < G6SP_RING_FRAMES)
		*revents = POLLOUT;
	return 0;
}

static int pcm_drain(snd_pcm_ioplug_t *io)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm || atomic_load_explicit(&pcm->paused, memory_order_acquire))
		return 0;
	struct timespec start;
	if (clock_gettime(CLOCK_MONOTONIC, &start) != 0)
		return 0;
	for (;;) {
		const uint32_t write_frame = atomic_load_explicit(&pcm->write_frame,
								 memory_order_acquire);
		const uint32_t read_frame = atomic_load_explicit(&pcm->read_frame,
								memory_order_acquire);
		if (write_frame == read_frame ||
		    atomic_load_explicit(&pcm->stopping, memory_order_acquire))
			break;
		struct timespec now;
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
			break;
		const int64_t elapsed_ns =
			(int64_t)(now.tv_sec - start.tv_sec) * 1000000000LL +
			(int64_t)now.tv_nsec - (int64_t)start.tv_nsec;
		if (elapsed_ns >= 500000000LL)
			break;
		sleep_ms(1);
	}
	return 0;
}

static int pcm_close(snd_pcm_ioplug_t *io)
{
	struct gta6fm_pcm *pcm = private_pcm(io);
	if (!pcm)
		return 0;
	atomic_store_explicit(&pcm->stopping, true, memory_order_release);
	signal_writer(pcm);
	if (pcm->worker_started)
		(void)pthread_join(pcm->worker, NULL);
	if (pcm->space_fd >= 0)
		close(pcm->space_fd);
	free(pcm->ring);
	free(pcm);
	return 0;
}

static const snd_pcm_ioplug_callback_t callbacks = {
	.start = pcm_start,
	.stop = pcm_stop,
	.pointer = pcm_pointer,
	.transfer = pcm_transfer,
	.close = pcm_close,
	.prepare = pcm_prepare,
	.drain = pcm_drain,
	.pause = pcm_pause,
	.resume = pcm_resume,
	.poll_descriptors_count = pcm_poll_count,
	.poll_descriptors = pcm_poll_descriptors,
	.poll_revents = pcm_poll_revents
};

SND_PCM_PLUGIN_DEFINE_FUNC(gta6fm)
{
	(void)root;
	(void)conf;
	if (stream != SND_PCM_STREAM_PLAYBACK)
		return -EINVAL;
	struct gta6fm_pcm *pcm = calloc(1, sizeof(*pcm));
	if (!pcm)
		return -ENOMEM;
	pcm->space_fd = -1;
	pcm->ring = malloc((size_t)G6SP_RING_FRAMES * 4u);
	if (!pcm->ring) {
		free(pcm);
		return -ENOMEM;
	}
	pcm->space_fd = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
	if (pcm->space_fd < 0) {
		free(pcm->ring);
		free(pcm);
		return -errno;
	}
	atomic_init(&pcm->stopping, false);
	/* Keep the endpoint writable during Soloist's initial ALSA pre-roll. */
	atomic_init(&pcm->paused, false);
	atomic_init(&pcm->connected, false);
	atomic_init(&pcm->write_frame, 0);
	atomic_init(&pcm->read_frame, 0);
	atomic_init(&pcm->flush_boundary, 0);
	atomic_init(&pcm->flush_epoch, 0);
	atomic_init(&pcm->completed_frames, 0);
	atomic_init(&pcm->pointer_base, 0);
	pcm->io.version = SND_PCM_IOPLUG_VERSION;
	pcm->io.name = "GTA6-FM Soloist PCM bridge";
	pcm->io.flags = SND_PCM_IOPLUG_FLAG_MONOTONIC;
	pcm->io.mmap_rw = 1;
	pcm->io.poll_fd = pcm->space_fd;
	pcm->io.poll_events = POLLIN;
	pcm->io.callback = &callbacks;
	pcm->io.private_data = pcm;
	int result = snd_pcm_ioplug_create(&pcm->io, name, stream, mode);
	if (result < 0) {
		close(pcm->space_fd);
		free(pcm->ring);
		free(pcm);
		return result;
	}

	const unsigned int access[] = {
		SND_PCM_ACCESS_MMAP_INTERLEAVED,
		SND_PCM_ACCESS_RW_INTERLEAVED
	};
	const unsigned int format = SND_PCM_FORMAT_S16_LE;
	result = snd_pcm_ioplug_set_param_list(&pcm->io,
		SND_PCM_IOPLUG_HW_ACCESS,
		(unsigned int)(sizeof(access) / sizeof(access[0])), access);
	if (result >= 0)
		result = snd_pcm_ioplug_set_param_list(&pcm->io,
			SND_PCM_IOPLUG_HW_FORMAT, 1, &format);
	if (result >= 0)
		result = snd_pcm_ioplug_set_param_minmax(&pcm->io,
			SND_PCM_IOPLUG_HW_CHANNELS, 2, 2);
	if (result >= 0)
		result = snd_pcm_ioplug_set_param_minmax(&pcm->io,
			SND_PCM_IOPLUG_HW_RATE, 44100, 44100);
	if (result >= 0)
		result = snd_pcm_ioplug_set_param_minmax(&pcm->io,
			SND_PCM_IOPLUG_HW_PERIODS, 2, 8);
	if (result >= 0)
		result = snd_pcm_ioplug_set_param_minmax(&pcm->io,
			SND_PCM_IOPLUG_HW_PERIOD_BYTES, 1024,
			G6SP_RING_FRAMES * 4u);
	if (result >= 0)
		result = snd_pcm_ioplug_set_param_minmax(&pcm->io,
			SND_PCM_IOPLUG_HW_BUFFER_BYTES, 2048,
			G6SP_RING_FRAMES * 4u);
	if (result >= 0)
		result = pthread_create(&pcm->worker, NULL, network_worker, pcm);
	if (result < 0 || result > 0) {
		if (result > 0)
			result = -result;
		(void)snd_pcm_ioplug_delete(&pcm->io);
		return result;
	}
	pcm->worker_started = true;
	*pcmp = pcm->io.pcm;
	return 0;
}

SND_PCM_PLUGIN_SYMBOL(gta6fm)
