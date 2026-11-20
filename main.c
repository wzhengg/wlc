#include "base.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define align_pow2(x, a) (((x)+(a)-1) & ~((a)-1))

// 0 is reserved for null
// 1 is implicitly assigned to wl_display
static u32 id = 2;

#define RINGSIZE (1 << 16) // 65536
static u8 recv_ring[RINGSIZE];
static u8 send_ring[RINGSIZE];

typedef struct {
	u8 *data;
	u32 head;
	u32 tail;
	u32 size;
} RingBuffer;

static void ring_buffer_init(RingBuffer *ring_buffer, void *data, u32 size)
{
	assert(size != 0 && (size & (size-1)) == 0); // power of 2
	ring_buffer->data = data;
	ring_buffer->size = size;
	ring_buffer->head = 0;
	ring_buffer->tail = 0;
}

static u32 ring_buffer_len(RingBuffer *ring_buffer)
{
	u32 len = ring_buffer->head - ring_buffer->tail;
	assert(len <= ring_buffer->size);
	return len;
}

static void ring_buffer_push_word(RingBuffer *ring_buffer, u32 word)
{
	assert(ring_buffer->size - ring_buffer_len(ring_buffer) >= 4);
	u32 idx = ring_buffer->head & (ring_buffer->size - 1);
	assert(idx%4 == 0);
	*(u32 *)&ring_buffer->data[idx] = word;
	ring_buffer->head += 4;
}

static void ring_buffer_push_string(RingBuffer *ring_buffer, char *s, u32 size)
{
	ring_buffer_push_word(ring_buffer, size);
	assert(ring_buffer->size - ring_buffer_len(ring_buffer) >= align_pow2(size, 4));

	u32 idx = ring_buffer->head & (ring_buffer->size - 1);

	u32 remaining_len = ring_buffer->size - ring_buffer_len(ring_buffer);
	u32 right_len = min(remaining_len, ring_buffer->size - idx);
	memcpy(ring_buffer->data + idx, s, right_len);
	ring_buffer->head += right_len;

	if (size > right_len) {
		memcpy(ring_buffer->data, s + right_len, size - right_len);
		ring_buffer->head += size - right_len;
	}

	while (ring_buffer->head % 4) {
		idx = ring_buffer->head & (ring_buffer->size - 1);
		ring_buffer->data[idx] = 0;
		ring_buffer->head += 1;
	}
}

// TODO: codegen

typedef struct {
	u32 id;
	s32 fd;

	RingBuffer in;
	RingBuffer out;
} WL_Display;

typedef struct {
	u32 id;
} WL_Callback;

typedef struct {
	u32 id;
	WL_Display *display;
} WL_Registry;

typedef u64 wl_msghdr;

static WL_Callback *wl_display_sync(WL_Display *wl_display, u32 new_id)
{
	u32 id = wl_display->id;
	u32 size = sizeof(wl_msghdr) + sizeof(new_id);
	u32 opcode = 0;

	ring_buffer_push_word(&wl_display->out, id);
	ring_buffer_push_word(&wl_display->out, (size << 16) | opcode);
	ring_buffer_push_word(&wl_display->out, new_id);

	// TODO: remove malloc
	WL_Callback * wl_callback = malloc(sizeof(WL_Callback));
	assert(wl_callback);
	wl_callback->id = new_id;
	return wl_callback;
}

static WL_Registry *wl_display_get_registry(WL_Display *wl_display, u32 new_id)
{
	u32 id = wl_display->id;
	u32 size = sizeof(wl_msghdr) + sizeof(new_id);
	u32 opcode = 1;

	ring_buffer_push_word(&wl_display->out, id);
	ring_buffer_push_word(&wl_display->out, (size << 16) | opcode);
	ring_buffer_push_word(&wl_display->out, new_id);

	// TODO: remove malloc
	WL_Registry *wl_registry = malloc(sizeof(WL_Registry));
	assert(wl_registry);
	wl_registry->id = new_id;
	wl_registry->display = wl_display;
	return wl_registry;
}

static void *wl_registry_bind(WL_Registry *wl_registry, char *interface, u32 version, u32 name)
{
	u32 interface_len = strlen(interface) + 1;

	u32 id = wl_registry->id;
	u32 size = sizeof(wl_msghdr);
	size += 4 + align_pow2(interface_len, 4);
	size += sizeof(version);
	size += sizeof(name);
	u32 opcode = 0;

	WL_Display *wl_display = wl_registry->display;
	ring_buffer_push_word(&wl_display->out, id);
	ring_buffer_push_word(&wl_display->out, (size << 16) | opcode);
	ring_buffer_push_string(&wl_display->out, interface, interface_len);
	ring_buffer_push_word(&wl_display->out, version);
	ring_buffer_push_word(&wl_display->out, name);

	// TODO: This could be one of many objects.
	return NULL;
}

static void flush_outgoing(WL_Display *wl_display)
{
	while (1) {
		u32 len = ring_buffer_len(&wl_display->out);

		u32 read_idx = wl_display->out.tail & (wl_display->out.size - 1);
		u32 write_idx = wl_display->out.head & (wl_display->out.size - 1);

		assert(read_idx%4 == 0 && write_idx%4 == 0);
		if (len < 8) {
			break;
		}

		u32 *word2 = (read_idx+4 < wl_display->out.size) ?
			(u32 *)&wl_display->out.data[read_idx+4] :
			(u32 *)&wl_display->out.data[0];
		u32 msg_len = *word2 >> 16;

		assert(msg_len >= 8 && msg_len%4 == 0);
		if (len < msg_len) {
			break;
		}

		u32 first_len = min(msg_len, wl_display->out.size - read_idx);
		struct iovec iovs[] = {
			{.iov_base = &wl_display->out.data[read_idx], .iov_len = first_len},
			{.iov_base = &wl_display->out.data[0],        .iov_len = msg_len - first_len}
		};
		struct msghdr req = {.msg_iov = iovs, .msg_iovlen = 2};

		ssize_t bytes_sent = sendmsg(wl_display->fd, &req, 0) ;
		if (bytes_sent == -1) {
			perror("sendmsg");
			exit(1);
		}
		assert(bytes_sent == msg_len);

		wl_display->out.tail += msg_len;
	}
}

static void receive_and_dispatch(WL_Display *wl_display)
{
	u32 len = ring_buffer_len(&wl_display->in);
	u32 left = wl_display->in.size - len;

	u32 write_idx = wl_display->in.head & (wl_display->in.size - 1);

	u32 first_len = min(left, wl_display->in.size - wl_display->in.head);
	struct iovec iovs[] = {
		{.iov_base = &wl_display->in.data[write_idx], .iov_len = first_len},
		{.iov_base = &wl_display->in.data[0],         .iov_len = left - first_len}
	};
	struct msghdr msg = {.msg_iov = iovs, .msg_iovlen = 2};

	ssize_t bytes_read = recvmsg(wl_display->fd, &msg, 0);
	if (bytes_read < 0) {
		perror("recvmsg peek");
		exit(1);
	}
	wl_display->in.head += bytes_read;

	while (1) {
		if (ring_buffer_len(&wl_display->in) < 8) {
			break;
		}

		u32 read_idx = wl_display->in.tail & (wl_display->in.size - 1);
		assert(read_idx%4 == 0);

		u32 *word2 = (read_idx + 4 < wl_display->in.size) ?
			(u32 *)&wl_display->in.data[read_idx+4] :
			(u32 *)&wl_display->in.data[0];
		u32 msg_len = *word2 >> 16;
		assert(msg_len >= 8 && msg_len%4 == 0);

		if (ring_buffer_len(&wl_display->in) < msg_len) {
			break;
		}

		u8 *buf = &wl_display->in.data[read_idx];
		if (wl_display->in.size - read_idx < msg_len) {
			// TODO: remove malloc
			buf = malloc(msg_len);
			u32 first_len = wl_display->in.size - read_idx;
			memcpy(buf, wl_display->in.data+read_idx, first_len);
			memcpy(buf+first_len, wl_display->in.data, msg_len-first_len);
		}

		for (u32 i = 0; i < msg_len; i += 4) {
			printf("0x%08X ", *(u32 *)&buf[i]);
		}
		printf("\n");

		if (buf != wl_display->in.data+read_idx) {
			free(buf);
		}

		wl_display->in.tail += msg_len;
	}
}

static WL_Display *wl_display_connect(void)
{
	char *xdg_runtime_dir = getenv("XDG_RUNTIME_DIR");
	char *wayland_display = getenv("WAYLAND_DISPLAY");
	if (!xdg_runtime_dir || !wayland_display) {
		return NULL;
	}

	struct sockaddr_un addr = {0};
	addr.sun_family = AF_UNIX;

	if (strlen(xdg_runtime_dir) + 1 + strlen(wayland_display) + 1 > sizeof(addr.sun_path)) {
		return NULL;
	}

	memcpy(addr.sun_path, xdg_runtime_dir, strlen(xdg_runtime_dir));
	addr.sun_path[strlen(xdg_runtime_dir)] = '/';
	memcpy(addr.sun_path + strlen(xdg_runtime_dir) + 1, wayland_display, strlen(wayland_display));

	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd == -1) {
		perror("socket");
		return NULL;
	}

	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
		perror("connect");
		assert(close(fd) == 0);
		return NULL;
	}

	// TODO: remove malloc
	WL_Display *wl_display = malloc(sizeof(WL_Display));
	assert(wl_display);
	wl_display->id = 1;
	wl_display->fd = fd;
	ring_buffer_init(&wl_display->in, send_ring, RINGSIZE);
	ring_buffer_init(&wl_display->out, recv_ring, RINGSIZE);
	return wl_display;
}

int main(void)
{
	WL_Display *wl_display = wl_display_connect();
	if (!wl_display) {
		exit(1);
	}

	WL_Registry *wl_registry = wl_display_get_registry(wl_display, id++);
	WL_Callback *wl_callback = wl_display_sync(wl_display, id++);
	flush_outgoing(wl_display);

	// TODO: No more sleeping
	sleep(1);
	printf("done sleeping\n");

	receive_and_dispatch(wl_display);

	// TODO: Do I also need to disconnect from the socket?
	if (close(wl_display->fd) == -1) {
	  perror("close");
	  exit(1);
	}
	free(wl_display);

	return 0;
}
