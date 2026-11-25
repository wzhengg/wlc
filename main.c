#include "base.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define align_pow2(x, a) (((x)+(a)-1) & ~((a)-1))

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

static u32 ring_buffer_read_index(RingBuffer *ring_buffer)
{
	u32 i = ring_buffer->tail & (ring_buffer->size - 1);
	assert(i%4 == 0);
	return i;
}

static u32 ring_buffer_write_index(RingBuffer *ring_buffer)
{
	u32 i = ring_buffer->head & (ring_buffer->size - 1);
	assert(i%4 == 0);
	return i;
}

static void ring_buffer_push_word(RingBuffer *ring_buffer, u32 word)
{
	assert(ring_buffer->size - ring_buffer_len(ring_buffer) >= 4);
	u32 idx = ring_buffer_write_index(ring_buffer);
	assert(idx%4 == 0);
	*(u32 *)(ring_buffer->data + idx) = word;
	ring_buffer->head += 4;
}

static void ring_buffer_push_string(RingBuffer *ring_buffer, char *s, u32 size)
{
	ring_buffer_push_word(ring_buffer, size);
	assert(ring_buffer->size - ring_buffer_len(ring_buffer) >= align_pow2(size, 4));

	u32 idx = ring_buffer_write_index(ring_buffer);

	u32 remaining_len = ring_buffer->size - ring_buffer_len(ring_buffer);
	u32 right_len = min(remaining_len, ring_buffer->size - idx);
	memcpy(ring_buffer->data + idx, s, right_len);
	ring_buffer->head += right_len;

	if (size > right_len) {
		memcpy(ring_buffer->data, s + right_len, size - right_len);
		ring_buffer->head += size - right_len;
	}

	while (ring_buffer->head % 4) {
		idx = ring_buffer_write_index(ring_buffer);
		ring_buffer->data[idx] = 0;
		ring_buffer->head += 1;
	}
}

// 0 is reserved for null
// 1 is implicitly assigned to wl_display
static u32 id = 2;

typedef struct WL_Display WL_Display;
typedef struct WL_Object WL_Object;

static u32 message_read_u32(u8 **body, u16 *size)
{
	assert(*size >= sizeof(u32));
	u32 x = *(u32 *)(*body);
	*body += 4;
	*size -= 4;
	return x;
}

static char *message_read_string(u8 **body, u16 *size)
{
	u32 len = message_read_u32(body, size);
	assert(*size >= len);
	char *s = (char *)*body;
	*body += align_pow2(len, 4);
	*size -= align_pow2(len, 4);
	return s;
}

typedef struct {
	WL_Object **data;
	u64 cap;
	u64 len;
} ObjectTable;

typedef void (*wl_dispatcher)(WL_Object *, u16, u8 *, u16);

struct WL_Object {
	u32 id;
	WL_Display *display;
	wl_dispatcher dispatch;
	void *listener;
};

struct WL_Display {
	WL_Object object;
	s32 fd;
	RingBuffer in;
	RingBuffer out;
	ObjectTable objects;
};

typedef u64 wl_wireheader;

struct wl_display_listener {
	void (*error)(u32, u32, char *);
	void (*delete_id)(u32);
};

struct wl_registry_listener {
	void (*global)(u32, char *, u32);
	void (*global_remove)(u32);
};

struct wl_callback_listener {
	void (*done)(u32);
};

static void wl_display_dispatch(WL_Object *object, u16 opcode, u8 *body, u16 size)
{
	struct wl_display_listener *listener = object->listener;

	switch (opcode) {
	case 0: // error
	{
		u32 object_id = message_read_u32(&body, &size);
		u32 code = message_read_u32(&body, &size);
		char *message = message_read_string(&body, &size);
		if (listener && listener->error)
			listener->error(object_id, code, message);
	} break;
	case 1: // delete_id
	{
		u32 id = message_read_u32(&body, &size);
		if (listener && listener->delete_id)
			listener->delete_id(id);
	} break;
	}
}

static void wl_registry_dispatch(WL_Object *object, u16 opcode, u8 *body, u16 size)
{
	struct wl_registry_listener *listener = object->listener;

	switch (opcode) {
	case 0: // global
	{
		u32 name = message_read_u32(&body, &size);
		char *interface = message_read_string(&body, &size);
		u32 version = message_read_u32(&body, &size);
		if (listener && listener->global)
			listener->global(name, interface, version);
	} break;
	case 1: // global_remove
	{
		u32 name = message_read_u32(&body, &size);
		if (listener && listener->global_remove)
			listener->global_remove(name);
	} break;
	}
}

static void wl_callback_dispatch(WL_Object *object, u16 opcode, u8 *body, u16 size)
{
	struct wl_callback_listener *listener = object->listener;

	switch (opcode) {
	case 0: // done
	{
		u32 callback_data = message_read_u32(&body, &size);
		if (listener && listener->done)
			listener->done(callback_data);
	} break;
	}
}

// MurmurHash3
static u32 hash32(u32 x)
{
	x ^= x >> 16;
	x *= 0x85ebca6b;
	x ^= x >> 13;
	x *= 0xc2b2ae35;
	x ^= x >> 16;
	return x;
}

static ObjectTable object_table_new(u64 cap)
{
	ObjectTable table = {0};
	// TODO: remove malloc
	WL_Object **data = malloc(cap * sizeof(WL_Object *));
	if (data) {
		table.data = data;
		table.cap = cap;
		table.len = 0;
	}
	return table;
}

static WL_Object *object_table_get(ObjectTable *table, u32 id)
{
	u32 i = hash32(id) % table->cap;
	return table->data[i];
}

static void object_table_put(ObjectTable *table, WL_Object *object)
{
	u32 i = hash32(object->id) % table->cap;
	assert(table->data[i] == NULL);
	table->data[i] = object;
	table->len++;
}

// TODO: codegen

typedef struct WL_Callback WL_Callback;
typedef struct WL_Registry WL_Registry;

static void wl_registry_add_listener(WL_Registry *wl_registry, struct wl_registry_listener *wl_registry_listener)
{
	WL_Object *object = (WL_Object *)wl_registry;
	assert(object->listener == NULL);
	object->listener = wl_registry_listener;
}

static WL_Callback *wl_display_sync(WL_Display *wl_display, u32 new_id)
{
	WL_Object *object = (WL_Object *)wl_display;

	u32 id = object->id;
	u32 size = sizeof(wl_wireheader) + sizeof(new_id);
	u32 opcode = 0;

	ring_buffer_push_word(&object->display->out, id);
	ring_buffer_push_word(&object->display->out, (size << 16) | opcode);
	ring_buffer_push_word(&object->display->out, new_id);

	// TODO: remove malloc
	WL_Object *wl_callback = malloc(sizeof(WL_Object));
	assert(wl_callback);
	wl_callback->id = new_id;
	wl_callback->display = wl_display;
	wl_callback->dispatch = wl_callback_dispatch;
	object_table_put(&wl_display->objects, wl_callback);
	return (WL_Callback *)wl_callback;
}

static WL_Registry *wl_display_get_registry(WL_Display *wl_display, u32 new_id)
{
	WL_Object *object = (WL_Object *)wl_display;

	u32 id = object->id;
	u32 size = sizeof(wl_wireheader) + sizeof(new_id);
	u32 opcode = 1;

	ring_buffer_push_word(&object->display->out, id);
	ring_buffer_push_word(&object->display->out, (size << 16) | opcode);
	ring_buffer_push_word(&object->display->out, new_id);

	// TODO: remove malloc
	WL_Object *wl_registry = malloc(sizeof(WL_Object));
	assert(wl_registry);
	wl_registry->id = new_id;
	wl_registry->display = wl_display;
	wl_registry->dispatch = wl_registry_dispatch;
	object_table_put(&wl_display->objects, wl_registry);
	return (WL_Registry *)wl_registry;
}

static void *wl_registry_bind(WL_Registry *wl_registry, char *interface, u32 version, u32 name)
{
	WL_Object *object = (WL_Object *)wl_registry;
	WL_Display *display = object->display;

	u32 interface_len = strlen(interface) + 1;

	u32 id = object->id;
	u32 size = sizeof(wl_wireheader);
	size += 4 + align_pow2(interface_len, 4);
	size += sizeof(version);
	size += sizeof(name);
	u32 opcode = 0;

	ring_buffer_push_word(&display->out, id);
	ring_buffer_push_word(&display->out, (size << 16) | opcode);
	ring_buffer_push_string(&display->out, interface, interface_len);
	ring_buffer_push_word(&display->out, version);
	ring_buffer_push_word(&display->out, name);

	// TODO: This could be one of many objects.
	// TODO: remove malloc
	WL_Object *new_object = malloc(sizeof(WL_Object));
	assert(new_object);
	new_object->id = id++;
	new_object->display = display;
	object_table_put(&display->objects, new_object);
	return new_object;
}

static void wl_registry_global(u32 name, char *interface, u32 version)
{
	printf("%u, %s, %u\n", name, interface, version);
}

static void wl_registry_global_remove(u32 name)
{
}

static struct wl_registry_listener wl_registry_listener = {
	.global = wl_registry_global,
	.global_remove = wl_registry_global_remove
};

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
		{.iov_base = wl_display->in.data + write_idx, .iov_len = first_len},
		{.iov_base = wl_display->in.data + 0,         .iov_len = left - first_len}
	};
	struct msghdr msg = {.msg_iov = iovs, .msg_iovlen = 2};

	ssize_t bytes_read = recvmsg(wl_display->fd, &msg, 0);
	if (bytes_read < 0) {
		perror("recvmsg");
		exit(1);
	}
	wl_display->in.head += bytes_read;

	while (1) {
		if (ring_buffer_len(&wl_display->in) < 8) {
			break;
		}

		u32 read_idx = ring_buffer_read_index(&wl_display->in);

		u32 *word2 = (read_idx + 4 < wl_display->in.size) ?
			(u32 *)(wl_display->in.data + read_idx + 4) :
			(u32 *)(wl_display->in.data);
		u32 msg_len = *word2 >> 16;
		assert(msg_len >= 8 && msg_len%4 == 0);

		if (ring_buffer_len(&wl_display->in) < msg_len) {
			break;
		}

		u8 *buf = wl_display->in.data + read_idx;
		if (wl_display->in.size - read_idx < msg_len) {
			// TODO: remove malloc
			buf = malloc(msg_len);
			u32 first_len = wl_display->in.size - read_idx;
			memcpy(buf, wl_display->in.data+read_idx, first_len);
			memcpy(buf+first_len, wl_display->in.data, msg_len-first_len);
		}

		// TODO: call event handler for object
		u32 id = *(u32 *)buf;
		u32 op = *(u32 *)(buf + 4) & 0xFFFF;
		u32 n = *(u32 *)(buf + 4) >> 16;

		WL_Object *object = object_table_get(&wl_display->objects, id);
		assert(object);
		object->dispatch(object, op, buf+8, n-8);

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
	wl_display->object.id = 1;
	wl_display->object.display = wl_display;
	wl_display->object.dispatch = wl_display_dispatch;
	wl_display->fd = fd;
	ring_buffer_init(&wl_display->in, send_ring, RINGSIZE);
	ring_buffer_init(&wl_display->out, recv_ring, RINGSIZE);
	wl_display->objects = object_table_new(128);
	object_table_put(&wl_display->objects, (WL_Object *)wl_display);
	return wl_display;
}

int main(void)
{
	WL_Display *wl_display = wl_display_connect();
	if (!wl_display) {
		exit(1);
	}

	WL_Registry *wl_registry = wl_display_get_registry(wl_display, id++);
	wl_registry_add_listener(wl_registry, &wl_registry_listener);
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
