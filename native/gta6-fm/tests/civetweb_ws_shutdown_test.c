/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L

#include "../third_party/cspot/cspot/bell/external/civetweb/include/civetdefines.h"
#include "../third_party/cspot/cspot/bell/external/civetweb/include/civetweb.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct fake_server {
	int listener;
};

static atomic_bool close_callback_entered;

static int send_all(int fd, const char *bytes, size_t length)
{
	size_t sent = 0;
	while (sent < length) {
		const ssize_t count = send(fd, bytes + sent, length - sent, 0);
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) return -1;
		sent += (size_t)count;
	}
	return 0;
}

static void *serve_then_disconnect(void *opaque)
{
	struct fake_server *server = opaque;
	const int client = accept(server->listener, NULL, NULL);
	close(server->listener);
	if (client < 0) return NULL;

	char request[2048];
	size_t used = 0;
	while (used + 1 < sizeof(request)) {
		const ssize_t count = recv(client, request + used,
		                          sizeof(request) - used - 1, 0);
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) break;
		used += (size_t)count;
		request[used] = '\0';
		if (strstr(request, "\r\n\r\n")) break;
	}

	static const char response[] =
		"HTTP/1.1 101 Switching Protocols\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Accept: HSmrc0sMlYUkAGmm5OPpG2HaGWk=\r\n"
		"\r\n";
	(void)send_all(client, response, sizeof(response) - 1);
	(void)shutdown(client, SHUT_RDWR);
	close(client);
	return NULL;
}

static void on_close(const struct mg_connection *connection, void *opaque)
{
	(void)connection;
	(void)opaque;
	atomic_store_explicit(&close_callback_entered, true, memory_order_release);
	const struct timespec delay = { .tv_sec = 0, .tv_nsec = 100000000L };
	(void)nanosleep(&delay, NULL);
}

int main(void)
{
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	const int listener = socket(AF_INET, SOCK_STREAM, 0);
	if (listener < 0 || bind(listener, (struct sockaddr *)&address,
	                         sizeof(address)) != 0 || listen(listener, 1) != 0) {
		perror("fake websocket listener");
		return 1;
	}
	socklen_t address_size = sizeof(address);
	if (getsockname(listener, (struct sockaddr *)&address, &address_size) != 0) {
		perror("fake websocket port");
		close(listener);
		return 1;
	}

	struct fake_server server = { .listener = listener };
	pthread_t server_thread;
	if (pthread_create(&server_thread, NULL, serve_then_disconnect, &server) != 0) {
		perror("fake websocket thread");
		close(listener);
		return 1;
	}

	(void)mg_init_library(0);
	char error[256] = {0};
	struct mg_connection *connection = mg_connect_websocket_client(
		"127.0.0.1", ntohs(address.sin_port), 0, error, sizeof(error),
		"/", NULL, NULL, on_close, NULL);
	if (!connection) {
		fprintf(stderr, "websocket connect failed: %s\n", error);
		(void)pthread_join(server_thread, NULL);
		return 1;
	}

	for (unsigned i = 0; i < 3000 &&
	     !atomic_load_explicit(&close_callback_entered, memory_order_acquire); ++i) {
		const struct timespec delay = { .tv_sec = 0, .tv_nsec = 1000000L };
		(void)nanosleep(&delay, NULL);
	}
	if (!atomic_load_explicit(&close_callback_entered, memory_order_acquire)) {
		fprintf(stderr, "websocket close callback did not run\n");
		mg_close_connection(connection);
		(void)pthread_join(server_thread, NULL);
		return 1;
	}

	/* The callback is deliberately held open. Close must join its thread before
	 * freeing mg_connection and the client context. */
	mg_close_connection(connection);
	(void)pthread_join(server_thread, NULL);
	mg_exit_library();
	return 0;
}
