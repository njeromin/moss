#include <errno.h>
#include <string.h>
#include <time.h>
#include <frg/mutex.hpp>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/lock.hpp>
#include <mlibc/os.hpp>

extern "C" {
#include <program/console.h>
#include <serial/client.h>
}

namespace {

constexpr char key_end = 0x04; // Ctrl-D
constexpr char key_backspace = 0x08;
constexpr char key_clear = 0x15; // Ctrl-U
constexpr char key_delete = 0x7f;

// Protects all of these. Not needed for output.
constinit FutexLock input_lock;
char keys[SERIAL_MAX_INPUT];
size_t key_count;
size_t next_key;
// The line which is being typed or, once it is complete, given to readers.
char line[1024];
size_t line_size;
size_t line_given;
bool line_complete;

// Memory for a message, which the kernel takes from the program. It is given back when
// there is no other, so that a program can still say that it has run out.
constexpr size_t reserve_size = 2 * FRAME_SIZE;
void *reserve;

void keep_reserve() {
	void *memory;
	if (__atomic_load_n(&reserve, __ATOMIC_RELAXED) || mlibc::sysdep<AnonAllocate>(reserve_size, &memory))
		return;
	void *none = nullptr;
	if (!__atomic_compare_exchange_n(&reserve, &none, memory, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
		mlibc::sysdep<AnonFree>(memory, reserve_size);
}

// Send what fits in one message.
int send(const char *data, size_t size) {
	int error = serial_write(PROGRAM_SLOT_CONSOLE, data, size);
	if (error != SYS_ERR_NO_MEM)
		return error;
	if (void *memory = __atomic_exchange_n(&reserve, nullptr, __ATOMIC_ACQ_REL); memory)
		mlibc::sysdep<AnonFree>(memory, reserve_size);
	// Earlier messages use memory until they have been read.
	for (int tries = 0; tries < 100; tries++) {
		error = serial_write(PROGRAM_SLOT_CONSOLE, data, size);
		if (error != SYS_ERR_NO_MEM)
			break;
		time_t seconds = 0;
		long nanoseconds = 1000000;
		mlibc::sysdep<Sleep>(CLOCK_MONOTONIC, &seconds, &nanoseconds);
	}
	keep_reserve();
	return error;
}

bool is_continuation(char c) {
	return (c & 0xc0) == 0x80;
}

// Remove a character, which may be several bytes.
void erase() {
	if (!line_size)
		return;
	while (line_size > 1 && is_continuation(line[line_size - 1]))
		line_size--;
	line_size--;
	os::console_write("\b \b", 3);
}

void type(char key) {
	if (key == '\r')
		key = '\n';
	if (key == '\n') {
		// There is always room for this.
		line[line_size++] = key;
		line_complete = true;
		os::console_write("\n", 1);
	} else if (key == key_end) {
		line_complete = true;
	} else if (key == key_backspace || key == key_delete) {
		erase();
	} else if (key == key_clear) {
		while (line_size)
			erase();
	} else if (static_cast<unsigned char>(key) < ' ' && key != '\t') {
		// Ignore other control keys.
	} else if (line_size < sizeof(line) - 1) {
		line[line_size++] = key;
		os::console_write(&key, 1);
	} else {
		os::console_write("\a", 1);
	}
}

} // namespace

namespace os {

int console_read(void *buffer, size_t size, size_t *actual) {
	*actual = 0;
	if (!size)
		return 0;
	frg::unique_lock guard{input_lock};
	while (!line_complete) {
		if (next_key == key_count) {
			size_t count;
			int error = serial_read(PROGRAM_SLOT_CONSOLE, keys, TIMEOUT_FOREVER, &count);
			if (error == SYS_ERR_PEER_CLOSED)
				return 0;
			if (error != SYS_OK)
				return EIO;
			key_count = count;
			next_key = 0;
			continue;
		}
		type(keys[next_key++]);
	}
	size_t left = line_size - line_given;
	*actual = size < left ? size : left;
	memcpy(buffer, line + line_given, *actual);
	line_given += *actual;
	if (line_given == line_size) {
		line_size = 0;
		line_given = 0;
		line_complete = false;
	}
	return 0;
}

void open_console() {
	keep_reserve();
}

int console_write(const void *data, size_t size) {
	auto bytes = static_cast<const char *>(data);
	while (size) {
		size_t length = size < CHANNEL_MAX_MESSAGE_BYTES ? size : CHANNEL_MAX_MESSAGE_BYTES;
		if (send(bytes, length) != SYS_OK)
			return EIO;
		bytes += length;
		size -= length;
	}
	return 0;
}

} // namespace os
