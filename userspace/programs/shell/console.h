#pragma once

#include <stdbool.h>
#include <stddef.h>

#define KEY_INTERRUPT 0x03  // Ctrl-C

// Wait for a key. Returns false once the console is gone.
bool console_get_key(char* key);

// Check for Ctrl-C while a command is busy, and forget what was typed before it.
// Anything else stays for the next line. Also true once the console is gone.
bool console_interrupted(void);

// Show text, moving to the start of the line for each line feed.
void console_write(const void* data, size_t size);
void console_print(const char* text);

// Show a name, without anything in it that could control the terminal.
void console_print_name(const char* name);

// Begin a new line, unless the last output ended with one.
void console_start_line(void);
