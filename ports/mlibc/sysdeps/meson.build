sysdep_supported_options = {
	'posix': true,
}

# In a static libc.a, only one of the two copies of each file gets linked.
os_sources = files(
	'generic/console.cpp',
	'generic/files.cpp',
	'generic/memory.cpp',
	'generic/process.cpp',
	'generic/entropy.cpp',
	'generic/time.cpp',
)
rtld_sources += os_sources
libc_sources += os_sources
libc_sources += files(
	'generic/entry.cpp',
	'generic/thread.cpp',
	host_machine.cpu_family() / 'thread.S',
)
