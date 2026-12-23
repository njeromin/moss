#include <errno.h>
#include <string.h>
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

int console_write(const void *data, size_t size) {
	return serial_write(PROGRAM_SLOT_CONSOLE, data, size) == SYS_OK ? 0 : EIO;
}

} // namespace os
