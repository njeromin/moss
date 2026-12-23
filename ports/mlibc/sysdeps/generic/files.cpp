#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <frg/mutex.hpp>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/lock.hpp>
#include <mlibc/os.hpp>

extern "C" {
#include <fsd/client.h>
#include <program/console.h>
}

// Files belong to the program, as the kernel only knows channels. The root is the
// directory which the program was given, since nothing above it can be reached.

namespace {

constexpr int max_files = 256;
constexpr int changeable_flags = O_APPEND | O_NONBLOCK;

// What a file descriptor refers to, which can be shared by several of them.
struct File {
	int references;
	bool is_console;
	bool is_directory;
	int flags;
	uint32_t channel;
	FutexLock lock; // Protects the offset.
	uint64_t offset; // Or the cookie of the next entry, for a directory.
	char path[FSD_MAX_PATH_LEN];
};
static_assert(sizeof(File) <= FRAME_SIZE);

// The extra reference keeps this from being closed.
constinit File console = {
	.references = 4,
	.is_console = true,
	.is_directory = false,
	.flags = O_RDWR,
	.channel = PROGRAM_SLOT_CONSOLE,
	.lock = {},
	.offset = 0,
	.path = {},
};

struct Descriptor {
	File *file;
	bool close_on_exec;
};

// Protects the table and the current directory.
constinit FutexLock table_lock;
constinit Descriptor table[max_files] = {{&console, false}, {&console, false}, {&console, false}};
constinit char current_directory[FSD_MAX_PATH_LEN] = "/";

// Channel to the root directory, or CAP_SLOT_NULL without a filesystem.
constinit uint32_t root = CAP_SLOT_NULL;

void release(File *file) {
	if (__atomic_sub_fetch(&file->references, 1, __ATOMIC_ACQ_REL))
		return;
	fsd_client_close(file->channel);
	mlibc::sysdep<AnonFree>(file, sizeof(File));
}

// Keeps a file while it is used, even if another thread closes it.
struct FileReference {
	explicit FileReference(int fd) {
		frg::unique_lock guard{table_lock};
		if (fd >= 0 && fd < max_files && table[fd].file) {
			file = table[fd].file;
			__atomic_fetch_add(&file->references, 1, __ATOMIC_RELAXED);
		}
	}
	FileReference(const FileReference &) = delete;
	FileReference &operator=(const FileReference &) = delete;
	~FileReference() {
		if (file)
			release(file);
	}
	explicit operator bool() const { return file; }
	File *operator->() const { return file; }

	File *file = nullptr;
};

// Give the caller's reference to the lowest free descriptor.
int add_descriptor(File *file, int first, bool close_on_exec, int *fd) {
	if (first < 0 || first >= max_files)
		return EINVAL;
	frg::unique_lock guard{table_lock};
	for (int i = first; i < max_files; i++) {
		if (!table[i].file) {
			table[i] = {file, close_on_exec};
			*fd = i;
			return 0;
		}
	}
	return EMFILE;
}

// Make a full path without ".", ".." or repeated slashes.
int resolve(const char *base, const char *path, char *out) {
	size_t length = 0;
	const char *parts[] = {*path == '/' ? "" : base, path};
	if (!*path)
		return ENOENT;
	for (const char *part : parts) {
		while (*part) {
			size_t size = strcspn(part, "/");
			if (size == 2 && part[0] == '.' && part[1] == '.') {
				while (length && out[--length] != '/')
					;
			} else if (size && !(size == 1 && part[0] == '.')) {
				if (size >= FSD_MAX_NAME_LEN || length + 1 + size >= FSD_MAX_PATH_LEN)
					return ENAMETOOLONG;
				out[length++] = '/';
				memcpy(out + length, part, size);
				length += size;
			}
			part += size;
			if (*part)
				part++;
		}
	}
	if (!length)
		out[length++] = '/';
	out[length] = 0;
	return 0;
}

int resolve_at(int directory, const char *path, char *out) {
	if (*path == '/' || directory == AT_FDCWD) {
		frg::unique_lock guard{table_lock};
		return resolve(current_directory, path, out);
	}
	FileReference file{directory};
	if (!file)
		return EBADF;
	if (!file->is_directory)
		return ENOTDIR;
	return resolve(file->path, path, out);
}

int open_path(const char *path, unsigned flags, uint32_t *channel, struct fsd_attr *attr) {
	if (root == CAP_SLOT_NULL)
		return ENOENT;
	return os::from_fsd(fsd_client_open(root, path, flags, channel, attr));
}

// Split a full path, and open the directory which it is in.
int open_parent(char *path, uint32_t *channel, const char **name) {
	if (!path[1])
		return EBUSY; // The root is not in any.
	char *slash = strrchr(path, '/');
	*slash = 0;
	*name = slash + 1;
	struct fsd_attr attr;
	return open_path(path, FSD_OPEN_DIRECTORY, channel, &attr);
}

// This fails if there is anything with that name. Files are open for writing.
int create(const char *path, uint32_t type, uint32_t *channel, struct fsd_attr *attr) {
	char parent[FSD_MAX_PATH_LEN];
	uint32_t directory;
	const char *name;
	strcpy(parent, path);
	if (int e = open_parent(parent, &directory, &name); e)
		return e == EBUSY ? EEXIST : e;
	int e = os::from_fsd(fsd_client_create(directory, name, type, channel, attr));
	fsd_client_close(directory);
	return e;
}

int remove(int directory, const char *path, uint32_t type) {
	char full[FSD_MAX_PATH_LEN];
	uint32_t parent;
	const char *name;
	if (int e = resolve_at(directory, path, full); e)
		return e;
	if (int e = open_parent(full, &parent, &name); e)
		return e;
	int e = os::from_fsd(fsd_client_unlink(parent, name, type));
	fsd_client_close(parent);
	return e;
}

void fill_stat(const struct fsd_attr *attr, struct stat *out) {
	memset(out, 0, sizeof(*out));
	mode_t type = S_IFREG;
	if (attr->type == FSD_NODE_DIR)
		type = S_IFDIR;
	else if (attr->type == FSD_NODE_SYMLINK)
		type = S_IFLNK;
	out->st_ino = attr->inode;
	out->st_mode = type | (attr->permissions & 07777);
	out->st_nlink = 1;
	out->st_size = attr->size;
	out->st_blksize = FRAME_SIZE;
	out->st_blocks = (attr->size + 511) / 512;
	int64_t seconds = attr->modified / 1000000000;
	int64_t nanoseconds = attr->modified % 1000000000;
	if (nanoseconds < 0) {
		seconds--;
		nanoseconds += 1000000000;
	}
	// The others are not known.
	out->st_mtim = {.tv_sec = seconds, .tv_nsec = nanoseconds};
	out->st_atim = out->st_ctim = out->st_mtim;
}

int check_transfer(const FileReference &file, int unwanted_mode) {
	if (!file || (file->flags & O_ACCMODE) == unwanted_mode)
		return EBADF;
	return file->is_directory ? EISDIR : 0;
}

int write_all(File *file, uint64_t offset, const void *buffer, size_t size, size_t *written) {
	*written = 0;
	while (*written < size) {
		size_t actual = 0;
		int e = os::from_fsd(fsd_client_write(file->channel, offset + *written,
				static_cast<const char *>(buffer) + *written, size - *written, &actual));
		if (e || !actual)
			return *written ? 0 : e;
		*written += actual;
	}
	return 0;
}

} // namespace

namespace os {

void open_files(const struct program_startup &startup) {
	const char *rest;
	auto entry = namespace_find(startup.entries, startup.entry_count, "/", &rest);
	if (entry)
		root = entry->channel;
	if (startup.directory && strlen(startup.directory) < sizeof(current_directory))
		strcpy(current_directory, startup.directory);
}

int from_fsd(int status) {
	switch (status) {
		case FSD_SUCCESS: return 0;
		case FSD_ERR_INVALID_ARG: return EINVAL;
		case FSD_ERR_NOT_FOUND: return ENOENT;
		case FSD_ERR_ALREADY_EXISTS: return EEXIST;
		case FSD_ERR_NOT_DIR: return ENOTDIR;
		case FSD_ERR_IS_DIR: return EISDIR;
		case FSD_ERR_NO_SPACE: return ENOSPC;
		case FSD_ERR_ACCESS_DENIED: return EACCES;
		case FSD_ERR_NOT_SUPPORTED: return ENOTSUP;
		case FSD_ERR_NAME_TOO_LONG: return ENAMETOOLONG;
		case FSD_ERR_READ_ONLY: return EROFS;
		case FSD_ERR_TOO_LARGE: return EFBIG;
		case FSD_ERR_NOT_EMPTY: return ENOTEMPTY;
		default: return EIO;
	}
}

} // namespace os

namespace mlibc {

int Sysdeps<Openat>::operator()(int directory, const char *path, int flags, mode_t, int *fd) {
	if ((flags & O_CREAT) && (flags & O_DIRECTORY))
		return EINVAL;
	void *memory;
	if (int e = sysdep<AnonAllocate>(sizeof(File), &memory); e)
		return e;
	auto file = static_cast<File *>(memory);
	file->references = 1;
	file->flags = flags & (O_ACCMODE | changeable_flags);

	unsigned fsd_flags = 0;
	int mode = flags & O_ACCMODE;
	if (mode == O_RDONLY || mode == O_RDWR)
		fsd_flags |= FSD_OPEN_READ;
	if (mode == O_WRONLY || mode == O_RDWR)
		fsd_flags |= FSD_OPEN_WRITE;
	if (flags & O_CREAT)
		fsd_flags |= FSD_OPEN_CREATE;
	if (flags & O_TRUNC)
		fsd_flags |= FSD_OPEN_TRUNCATE;
	if (flags & O_DIRECTORY)
		fsd_flags |= FSD_OPEN_DIRECTORY;

	struct fsd_attr attr;
	int e = resolve_at(directory, path, file->path);
	if (!e && (flags & O_CREAT) && (flags & O_EXCL)) {
		// Report files which exist even if none can be created.
		e = open_path(file->path, 0, &file->channel, &attr);
		if (!e)
			e = EEXIST;
		else if (e == ENOENT)
			e = create(file->path, FSD_NODE_FILE, &file->channel, &attr);
	} else if (!e && (flags & O_CREAT)) {
		// Files which exist can be opened even if none can be created.
		e = open_path(file->path, fsd_flags & ~FSD_OPEN_CREATE, &file->channel, &attr);
		if (e == ENOENT)
			e = open_path(file->path, fsd_flags, &file->channel, &attr);
	} else if (!e) {
		e = open_path(file->path, fsd_flags, &file->channel, &attr);
	}
	if (!e) {
		file->is_directory = attr.type == FSD_NODE_DIR;
		if (file->is_directory && (fsd_flags & FSD_OPEN_WRITE))
			e = EISDIR;
	}
	if (!e)
		e = add_descriptor(file, 0, flags & O_CLOEXEC, fd);
	if (e)
		release(file);
	return e;
}

int Sysdeps<Open>::operator()(const char *path, int flags, mode_t mode, int *fd) {
	return sysdep<Openat>(AT_FDCWD, path, flags, mode, fd);
}

int Sysdeps<Close>::operator()(int fd) {
	File *file = nullptr;
	{
		frg::unique_lock guard{table_lock};
		if (fd >= 0 && fd < max_files) {
			file = table[fd].file;
			table[fd] = {};
		}
	}
	if (!file)
		return EBADF;
	release(file);
	return 0;
}

int Sysdeps<Read>::operator()(int fd, void *buffer, size_t size, ssize_t *bytes_read) {
	FileReference file{fd};
	if (int e = check_transfer(file, O_WRONLY); e)
		return e;
	size_t actual = 0;
	int e;
	if (file->is_console) {
		e = os::console_read(buffer, size, &actual);
	} else {
		frg::unique_lock guard{file->lock};
		e = size ? os::from_fsd(fsd_client_read(file->channel, file->offset, buffer, size, &actual)) : 0;
		file->offset += actual;
	}
	*bytes_read = actual;
	return e;
}

int Sysdeps<Pread>::operator()(int fd, void *buffer, size_t size, off_t offset, ssize_t *bytes_read) {
	FileReference file{fd};
	if (int e = check_transfer(file, O_WRONLY); e)
		return e;
	if (file->is_console)
		return ESPIPE;
	if (offset < 0)
		return EINVAL;
	size_t actual = 0;
	int e = size ? os::from_fsd(fsd_client_read(file->channel, offset, buffer, size, &actual)) : 0;
	*bytes_read = actual;
	return e;
}

int Sysdeps<Write>::operator()(int fd, const void *buffer, size_t size, ssize_t *bytes_written) {
	FileReference file{fd};
	if (!file || (file->flags & O_ACCMODE) == O_RDONLY)
		return EBADF;
	if (file->is_console) {
		*bytes_written = size;
		return os::console_write(buffer, size);
	}
	frg::unique_lock guard{file->lock};
	if (file->flags & O_APPEND) {
		struct fsd_attr attr;
		if (int e = os::from_fsd(fsd_client_stat(file->channel, &attr)); e)
			return e;
		file->offset = attr.size;
	}
	size_t written;
	int e = write_all(file.file, file->offset, buffer, size, &written);
	file->offset += written;
	*bytes_written = written;
	return e;
}

int Sysdeps<Pwrite>::operator()(int fd, const void *buffer, size_t size, off_t offset, ssize_t *bytes_written) {
	FileReference file{fd};
	if (!file || (file->flags & O_ACCMODE) == O_RDONLY)
		return EBADF;
	if (file->is_console)
		return ESPIPE;
	if (offset < 0)
		return EINVAL;
	size_t written;
	int e = write_all(file.file, offset, buffer, size, &written);
	*bytes_written = written;
	return e;
}

int Sysdeps<Ftruncate>::operator()(int fd, off_t size) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	if (file->is_console || file->is_directory || size < 0 || (file->flags & O_ACCMODE) == O_RDONLY)
		return EINVAL;
	return os::from_fsd(fsd_client_truncate(file->channel, size));
}

int Sysdeps<Mkdirat>::operator()(int directory, const char *path, mode_t) {
	char full[FSD_MAX_PATH_LEN];
	if (int e = resolve_at(directory, path, full); e)
		return e;
	return create(full, FSD_NODE_DIR, nullptr, nullptr);
}

int Sysdeps<Mkdir>::operator()(const char *path, mode_t mode) {
	return sysdep<Mkdirat>(AT_FDCWD, path, mode);
}

int Sysdeps<Unlinkat>::operator()(int directory, const char *path, int flags) {
	if (flags & ~AT_REMOVEDIR)
		return EINVAL;
	return remove(directory, path, (flags & AT_REMOVEDIR) ? FSD_NODE_DIR : FSD_NODE_FILE);
}

int Sysdeps<Renameat>::operator()(int old_directory, const char *old_path, int new_directory, const char *new_path) {
	char from[FSD_MAX_PATH_LEN];
	char to[FSD_MAX_PATH_LEN];
	if (int e = resolve_at(old_directory, old_path, from); e)
		return e;
	if (int e = resolve_at(new_directory, new_path, to); e)
		return e;
	if (!from[1] || !to[1])
		return EBUSY; // The root stays where it is.
	if (root == CAP_SLOT_NULL)
		return ENOENT;
	return os::from_fsd(fsd_client_rename(root, from, to));
}

int Sysdeps<Rename>::operator()(const char *old_path, const char *new_path) {
	return sysdep<Renameat>(AT_FDCWD, old_path, AT_FDCWD, new_path);
}

int Sysdeps<Fsync>::operator()(int fd) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	return file->is_console ? EINVAL : os::from_fsd(fsd_client_sync(file->channel));
}

int Sysdeps<Fdatasync>::operator()(int fd) {
	return sysdep<Fsync>(fd);
}

void Sysdeps<Sync>::operator()() {
	if (root != CAP_SLOT_NULL)
		fsd_client_sync(root);
}

int Sysdeps<Rmdir>::operator()(const char *path) {
	return sysdep<Unlinkat>(AT_FDCWD, path, AT_REMOVEDIR);
}

int Sysdeps<Seek>::operator()(int fd, off_t offset, int whence, off_t *new_offset) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	if (file->is_console)
		return ESPIPE;
	frg::unique_lock guard{file->lock};
	off_t base = 0;
	if (whence == SEEK_CUR) {
		base = file->offset;
	} else if (whence == SEEK_END) {
		struct fsd_attr attr;
		if (int e = os::from_fsd(fsd_client_stat(file->channel, &attr)); e)
			return e;
		base = attr.size;
	} else if (whence != SEEK_SET) {
		return EINVAL;
	}
	off_t target;
	if (__builtin_add_overflow(base, offset, &target))
		return EOVERFLOW;
	if (target < 0)
		return EINVAL;
	file->offset = target;
	*new_offset = target;
	return 0;
}

int Sysdeps<Isatty>::operator()(int fd) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	return file->is_console ? 0 : ENOTTY;
}

int Sysdeps<Stat>::operator()(fsfd_target target, int fd, const char *path, int, struct stat *out) {
	struct fsd_attr attr;
	if (target == fsfd_target::fd) {
		FileReference file{fd};
		if (!file)
			return EBADF;
		if (file->is_console) {
			memset(out, 0, sizeof(*out));
			out->st_mode = S_IFCHR | 0620;
			out->st_nlink = 1;
			out->st_blksize = FRAME_SIZE;
			return 0;
		}
		if (int e = os::from_fsd(fsd_client_stat(file->channel, &attr)); e)
			return e;
	} else {
		char full[FSD_MAX_PATH_LEN];
		uint32_t channel;
		if (int e = resolve_at(target == fsfd_target::path ? AT_FDCWD : fd, path, full); e)
			return e;
		if (int e = open_path(full, 0, &channel, &attr); e)
			return e;
		fsd_client_close(channel);
	}
	fill_stat(&attr, out);
	return 0;
}

int Sysdeps<Access>::operator()(const char *path, int mode) {
	char full[FSD_MAX_PATH_LEN];
	uint32_t channel;
	struct fsd_attr attr;
	if (int e = resolve_at(AT_FDCWD, path, full); e)
		return e;
	int e = open_path(full, (mode & W_OK) ? FSD_OPEN_WRITE : 0, &channel, &attr);
	if (e == EISDIR) // Only files are opened for writing.
		e = open_path(full, 0, &channel, &attr);
	if (e)
		return e;
	fsd_client_close(channel);
	return (mode & X_OK) && !(attr.permissions & 0111) ? EACCES : 0;
}

int Sysdeps<Dup>::operator()(int fd, int flags, int *new_fd) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	int e = add_descriptor(file.file, 0, flags & O_CLOEXEC, new_fd);
	if (!e)
		file.file = nullptr; // The descriptor has the reference now.
	return e;
}

int Sysdeps<Dup2>::operator()(int fd, int flags, int new_fd) {
	FileReference file{fd};
	if (!file || new_fd < 0 || new_fd >= max_files)
		return EBADF;
	if (fd == new_fd)
		return 0;
	File *replaced;
	{
		frg::unique_lock guard{table_lock};
		replaced = table[new_fd].file;
		table[new_fd] = {file.file, (flags & O_CLOEXEC) != 0};
	}
	file.file = nullptr;
	if (replaced)
		release(replaced);
	return 0;
}

int Sysdeps<Fcntl>::operator()(int fd, int request, va_list args, int *result) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	*result = 0;
	switch (request) {
		case F_DUPFD:
		case F_DUPFD_CLOEXEC: {
			int e = add_descriptor(file.file, va_arg(args, int), request == F_DUPFD_CLOEXEC, result);
			if (!e)
				file.file = nullptr;
			return e;
		}
		case F_GETFD: {
			frg::unique_lock guard{table_lock};
			*result = table[fd].close_on_exec ? FD_CLOEXEC : 0;
			return 0;
		}
		case F_SETFD: {
			int flags = va_arg(args, int);
			frg::unique_lock guard{table_lock};
			table[fd].close_on_exec = flags & FD_CLOEXEC;
			return 0;
		}
		case F_GETFL:
			*result = __atomic_load_n(&file->flags, __ATOMIC_RELAXED);
			return 0;
		case F_SETFL: {
			int flags = va_arg(args, int) & changeable_flags;
			__atomic_store_n(&file->flags, (file->flags & ~changeable_flags) | flags, __ATOMIC_RELAXED);
			return 0;
		}
		default:
			return EINVAL;
	}
}

int Sysdeps<OpenDir>::operator()(const char *path, int *handle) {
	return sysdep<Open>(path, O_RDONLY | O_DIRECTORY, 0, handle);
}

int Sysdeps<ReadEntries>::operator()(int handle, void *buffer, size_t max_size, size_t *bytes_read) {
	constexpr size_t largest = (offsetof(struct dirent, d_name) + FSD_MAX_NAME_LEN + 7) & ~size_t{7};
	FileReference file{handle};
	if (!file)
		return EBADF;
	if (!file->is_directory)
		return ENOTDIR;
	if (max_size < largest)
		return EINVAL;
	frg::unique_lock guard{file->lock};
	*bytes_read = 0;
	// One at a time, since a cookie is only known for the last of several.
	while (max_size - *bytes_read >= largest) {
		struct fsd_dirent entry;
		size_t count;
		if (int e = os::from_fsd(fsd_client_readdir(file->channel, &file->offset, &entry, 1, &count)); e)
			return *bytes_read ? 0 : e;
		if (!count)
			break;
		auto out = reinterpret_cast<struct dirent *>(static_cast<char *>(buffer) + *bytes_read);
		size_t length = strnlen(entry.name, FSD_MAX_NAME_LEN - 1);
		out->d_ino = entry.inode;
		out->d_off = file->offset;
		out->d_reclen = (offsetof(struct dirent, d_name) + length + 1 + 7) & ~size_t{7};
		out->d_type = entry.type == FSD_NODE_FILE ? DT_REG
				: entry.type == FSD_NODE_DIR ? DT_DIR
				: entry.type == FSD_NODE_SYMLINK ? DT_LNK : DT_UNKNOWN;
		memcpy(out->d_name, entry.name, length);
		out->d_name[length] = 0;
		*bytes_read += out->d_reclen;
	}
	return 0;
}

int Sysdeps<GetCwd>::operator()(char *buffer, size_t size) {
	frg::unique_lock guard{table_lock};
	size_t length = strlen(current_directory);
	if (length >= size)
		return ERANGE;
	memcpy(buffer, current_directory, length + 1);
	return 0;
}

int Sysdeps<Chdir>::operator()(const char *path) {
	char full[FSD_MAX_PATH_LEN];
	uint32_t channel;
	if (int e = resolve_at(AT_FDCWD, path, full); e)
		return e;
	if (int e = open_path(full, FSD_OPEN_DIRECTORY, &channel, nullptr); e)
		return e;
	fsd_client_close(channel);
	frg::unique_lock guard{table_lock};
	strcpy(current_directory, full);
	return 0;
}

int Sysdeps<Fchdir>::operator()(int fd) {
	FileReference file{fd};
	if (!file)
		return EBADF;
	if (!file->is_directory)
		return ENOTDIR;
	frg::unique_lock guard{table_lock};
	strcpy(current_directory, file->path);
	return 0;
}

} // namespace mlibc
