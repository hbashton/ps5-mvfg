/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/futex.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int listener_fd = -1;
static int futex_word;
static volatile sig_atomic_t signal_seen;
static const char request_text[] = "connect-smoke";
static const char response_text[] = "ok";

struct signal_context {
	pthread_t target;
	int result;
};

static void note_signal(int signal_number)
{
	(void)signal_number;
	signal_seen = 1;
}

static void *interrupt_epoll_wait(void *opaque)
{
	struct signal_context *context = opaque;
	const struct timespec delay = { .tv_sec = 0, .tv_nsec = 50000000 };
	(void)nanosleep(&delay, NULL);
	context->result = pthread_kill(context->target, SIGUSR1);
	return NULL;
}

static int check_epoll_signal_interrupt(void)
{
	struct sigaction action;
	struct sigaction previous_action;
	struct epoll_event event;
	struct signal_context context = { .target = pthread_self(), .result = -1 };
	pthread_t signaler;
	int epoll_fd = -1;
	int signaler_started = 0;
	int wait_result;
	int wait_errno;

	memset(&action, 0, sizeof(action));
	action.sa_handler = note_signal;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGUSR1, &action, &previous_action) != 0)
		return -1;
	signal_seen = 0;
	epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (epoll_fd < 0)
		goto fail;
	if (pthread_create(&signaler, NULL, interrupt_epoll_wait, &context) != 0)
		goto fail;
	signaler_started = 1;
	errno = 0;
	wait_result = epoll_wait(epoll_fd, &event, 1, 1000);
	wait_errno = errno;
	if (pthread_join(signaler, NULL) != 0)
		goto fail;
	signaler_started = 0;
	close(epoll_fd);
	if (sigaction(SIGUSR1, &previous_action, NULL) != 0)
		return -1;
	return wait_result == -1 && wait_errno == EINTR && context.result == 0 &&
	       signal_seen ? 0 : -1;

fail:
	if (signaler_started)
		(void)pthread_join(signaler, NULL);
	if (epoll_fd >= 0)
		close(epoll_fd);
	(void)sigaction(SIGUSR1, &previous_action, NULL);
	return -1;
}

static void *wake_futex_waiter(void *unused)
{
	(void)unused;
	const struct timespec delay = { .tv_sec = 0, .tv_nsec = 10000000 };
	(void)nanosleep(&delay, NULL);
	__atomic_store_n(&futex_word, 1, __ATOMIC_RELEASE);
	(void)syscall(SYS_futex, &futex_word,
		      FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, NULL, NULL, 0);
	return NULL;
}

static int check_futex_wait_wake(void)
{
	pthread_t waiter;
	if (pthread_create(&waiter, NULL, wake_futex_waiter, NULL) != 0)
		return -1;
	while (__atomic_load_n(&futex_word, __ATOMIC_ACQUIRE) == 0) {
		const struct timespec timeout = { .tv_sec = 1, .tv_nsec = 0 };
		long result = syscall(SYS_futex, &futex_word,
				     FUTEX_WAIT | FUTEX_PRIVATE_FLAG, 0,
				     &timeout, NULL, 0);
		if (result < 0 && errno != EAGAIN && errno != EINTR &&
		    errno != ETIMEDOUT)
			return -1;
	}
	return pthread_join(waiter, NULL);
}

static int expect_enosys(long syscall_number)
{
	errno = 0;
	return syscall(syscall_number) == -1 && errno == ENOSYS;
}

static int check_guest_compat(void)
{
	int inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (inotify_fd < 0)
		return -1;
	close(inotify_fd);

	struct sigevent notification;
	memset(&notification, 0, sizeof(notification));
	notification.sigev_notify = SIGEV_NONE;
	timer_t timer;
	if (timer_create(CLOCK_MONOTONIC, &notification, &timer) != 0)
		return -1;
	if (timer_delete(timer) != 0)
		return -1;

	if (!expect_enosys(SYS_vhangup) || !expect_enosys(SYS_splice) ||
	    !expect_enosys(SYS_tee) || !expect_enosys(SYS_vmsplice))
		return -1;
	return 0;
}

static int write_exact(int fd, const void *buffer, size_t length)
{
	const unsigned char *bytes = buffer;
	size_t offset = 0;
	while (offset < length) {
		ssize_t count = write(fd, bytes + offset, length - offset);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			return -1;
		offset += (size_t)count;
	}
	return 0;
}

static int read_exact(int fd, void *buffer, size_t length)
{
	unsigned char *bytes = buffer;
	size_t offset = 0;
	while (offset < length) {
		ssize_t count = read(fd, bytes + offset, length - offset);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			return -1;
		offset += (size_t)count;
	}
	return 0;
}

static void *serve_one_client(void *unused)
{
	(void)unused;
	struct pollfd ready = { .fd = listener_fd, .events = POLLIN };
	int poll_result;
	do {
		poll_result = poll(&ready, 1, 3000);
	} while (poll_result < 0 && errno == EINTR);
	if (poll_result <= 0 || !(ready.revents & POLLIN))
		return (void *)(intptr_t)1;
	int client_fd;
	do {
		client_fd = accept(listener_fd, NULL, NULL);
	} while (client_fd < 0 && errno == EINTR);
	if (client_fd < 0)
		return (void *)(intptr_t)1;

	char request[sizeof(request_text)];
	int failed = read_exact(client_fd, request, sizeof(request)) != 0 ||
		memcmp(request, request_text, sizeof(request_text)) != 0;
	if (!failed)
		failed = write_exact(client_fd, response_text,
				     sizeof(response_text)) != 0;
	close(client_fd);
	return (void *)(intptr_t)failed;
}

int main(void)
{
	int result = 1;
	int client_fd = -1;
	int epoll_fd = -1;
	pthread_t server_thread;
	int thread_started = 0;
	void *thread_result = NULL;
	struct sockaddr_in address;
	struct utsname guest_name;
	if (uname(&guest_name) != 0 || guest_name.domainname[0] != '\0' ||
	    memchr(guest_name.domainname, '\0', sizeof(guest_name.domainname)) == NULL)
		goto done;
	if (check_futex_wait_wake() != 0)
		goto done;
	if (check_guest_compat() != 0)
		goto done;
	if (check_epoll_signal_interrupt() != 0)
		goto done;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	listener_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listener_fd < 0 ||
	    bind(listener_fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    listen(listener_fd, 1) != 0)
		goto done;

	socklen_t address_size = sizeof(address);
	if (getsockname(listener_fd, (struct sockaddr *)&address,
			&address_size) != 0)
		goto done;
	if (pthread_create(&server_thread, NULL, serve_one_client, NULL) != 0)
		goto done;
	thread_started = 1;

	client_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (client_fd < 0 ||
	    connect(client_fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
	    write_exact(client_fd, request_text, sizeof(request_text)) != 0)
		goto done;

	epoll_fd = epoll_create1(EPOLL_CLOEXEC);
	if (epoll_fd < 0)
		goto done;
	struct epoll_event interest;
	memset(&interest, 0, sizeof(interest));
	interest.events = EPOLLIN;
	interest.data.fd = client_fd;
	if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &interest) != 0)
		goto done;
	struct epoll_event ready;
	int ready_count;
	do {
		ready_count = epoll_wait(epoll_fd, &ready, 1, 3000);
	} while (ready_count < 0 && errno == EINTR);
	if (ready_count != 1 || ready.data.fd != client_fd ||
	    !(ready.events & EPOLLIN))
		goto done;
	struct epoll_event peek;
	long peek_count = syscall(SYS_epoll_pwait, epoll_fd, &peek, 1, 0,
				  NULL, sizeof(uint64_t));
	if (peek_count != 1 || peek.data.fd != client_fd ||
	    !(peek.events & EPOLLIN))
		goto done;

	char response[sizeof(response_text)];
	if (read_exact(client_fd, response, sizeof(response)) != 0 ||
	    memcmp(response, response_text, sizeof(response_text)) != 0)
		goto done;
	result = 0;

done:
	if (client_fd >= 0)
		close(client_fd);
	if (epoll_fd >= 0)
		close(epoll_fd);
	if (thread_started && pthread_join(server_thread, &thread_result) != 0)
		result = 1;
	if (thread_result != NULL)
		result = 1;
	if (listener_fd >= 0)
		close(listener_fd);
	if (result == 0)
		puts("qemu-linux-user-network-smoke-ok");
	return result;
}
