// Included before every file of Lua.
#pragma once

#define LUA_USE_POSIX

// Modules are looked for from the current directory, which is all that a program can
// reach. They cannot be written in C, as there is no dynamic linking.
#define LUA_PATH_DEFAULT "./?.lua;./?/init.lua"
#define LUA_CPATH_DEFAULT ""
