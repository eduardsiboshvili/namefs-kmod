/*-
 * Copyright (c) 2026 Eduard Siboshvili
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/types.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
option(struct iovec *iov, const char *key, const void *value, size_t len)
{
	iov[0].iov_base = __DECONST(void *, key);
	iov[0].iov_len = strlen(key) + 1;
	iov[1].iov_base = __DECONST(void *, value);
	iov[1].iov_len = len;
}

/* Validate every option before touching the destination. */
static void
mount_options(char *list, int *flags, bool *create_target, bool *sockets)
{
	char *opt;

	while ((opt = strsep(&list, ",")) != NULL) {
		if (strcmp(opt, "ro") == 0)
			*flags |= MNT_RDONLY;
		else if (strcmp(opt, "noexec") == 0)
			*flags |= MNT_NOEXEC;
		else if (strcmp(opt, "nosuid") == 0)
			*flags |= MNT_NOSUID;
		else if (strcmp(opt, "mkdir") == 0)
			*create_target = true;
		else if (strcmp(opt, "sockets") == 0)
			*sockets = true;
		else if (strcmp(opt, "rw") == 0)
			*flags &= ~MNT_RDONLY;
		else
			errx(2, "unsupported mount option: %s", opt);
	}
}

static bool
ensure_socket_mountpoint(const char *path)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct stat st;
	int fd, error;

	if (lstat(path, &st) == 0) {
		if (!S_ISSOCK(st.st_mode))
			errx(1, "watch target must be a socket node: %s", path);

		return (false);
	}
	if (errno != ENOENT)
		err(1, "%s", path);

	if (strlcpy(addr.sun_path, path, sizeof(addr.sun_path)) >=
	    sizeof(addr.sun_path))
		errx(1, "watch target exceeds UNIX socket path length");

	addr.sun_len = SUN_LEN(&addr);
	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd == -1)
		err(1, "socket");
	if (bind(fd, (struct sockaddr *)&addr, addr.sun_len) == -1) {
		error = errno;
		close(fd);
		errno = error;
		err(1, "create watch target %s", path);
	}

	close(fd);
	return (true);
}

int
main(int argc, char **argv)
{
	struct iovec iov[14];
	struct stat source, target;
	char cwd[PATH_MAX], from[PATH_MAX], to[PATH_MAX], watch[PATH_MAX];
	char endpoint[PATH_MAX];
	const char *source_path, *socket_leaf, *watch_target;
	bool create_target, directory_only, fifos, once, sockets, watch_created;
	int ch, error, fd, flags, len, niov;

	create_target = directory_only = sockets = false;
	socket_leaf = watch_target = NULL;
	fifos = once = watch_created = false;
	flags = MNT_RDONLY;
	while ((ch = getopt(argc, argv, "1Fdo:prs:w:")) != -1) {
		switch (ch) {
		case '1':
			once = true;
			break;
		case 'F':
			fifos = true;
			break;
		case 'd':
			directory_only = true;
			break;
		case 'o':
			mount_options(optarg, &flags, &create_target, &sockets);
			break;
		case 's':
			socket_leaf = optarg;
			break;
		case 'w':
			watch_target = optarg;
			break;
		case 'r':
			flags |= MNT_RDONLY;
			break;
		case 'p':
			create_target = true;
			break;
		default:
			errx(2, "usage: %s [-1Fdpr] [-o opts] [-s socket] [-w file] SOURCE TARGET",
			    getprogname());
		}
	}

	if (argc - optind != 2)
		errx(2, "usage: %s [-1Fdpr] [-o opts] [-s socket] [-w file] SOURCE TARGET",
			    getprogname());

	if (once && watch_target == NULL)
		errx(2, "-1 requires -w");

	if (watch_target != NULL &&
	    (socket_leaf == NULL || watch_target[0] != '/' || geteuid() != 0))
		errx(2, "-w requires root, -s and an absolute target path");

	if (socket_leaf != NULL)
		sockets = true;

	source_path = argv[optind];
	if (source_path[0] != '/') {
		if (getcwd(cwd, sizeof(cwd)) == NULL)
			err(1, "getcwd");

		len = snprintf(from, sizeof(from), "%s/%s", cwd, source_path);
		if (len < 0 || (size_t)len >= sizeof(from))
			errx(1, "source path too long");

		source_path = from;
	}

	if (lstat(source_path, &source) == -1)
		err(1, "%s", source_path);

	if (!S_ISDIR(source.st_mode) &&
	    (directory_only || !S_ISREG(source.st_mode)))
		errx(1, "unsupported source type: %s", source_path);

	if ((flags & MNT_RDONLY) == 0 && !S_ISREG(source.st_mode))
		errx(2, "rw is supported only for regular file mounts");

	if ((sockets || fifos) && !S_ISDIR(source.st_mode))
		errx(2, "IPC export requires a directory source");

	if (realpath(argv[optind + 1], to) == NULL) {
		if (!create_target || errno != ENOENT)
			err(1, "%s", argv[optind + 1]);

		if (S_ISDIR(source.st_mode)) {
			if (mkdir(argv[optind + 1], 0755) == -1 && errno != EEXIST)
				err(1, "mkdir %s", argv[optind + 1]);
		} else {
			fd = open(argv[optind + 1], O_CREAT | O_EXCL | O_WRONLY,
			    0644);
			if (fd == -1 && errno != EEXIST)
				err(1, "create %s", argv[optind + 1]);

			if (fd >= 0 && close(fd) == -1)
				err(1, "close");
		}

		if (realpath(argv[optind + 1], to) == NULL)
			err(1, "%s", argv[optind + 1]);
	}

	if (stat(to, &target) == -1)
		err(1, "%s", to);

	if ((source.st_mode & S_IFMT) != (target.st_mode & S_IFMT))
		errx(1, "target type differs from source: %s", to);

	option(&iov[0], "fstype", "namefs", sizeof("namefs"));
	option(&iov[2], "fspath", to, strlen(to) + 1);
	option(&iov[4], "target", source_path, strlen(source_path) + 1);
	niov = 6;
	if (sockets) {
		option(&iov[niov], "sockets", NULL, 0);
		niov += 2;
	}
	if (socket_leaf != NULL) {
		option(&iov[niov], "socket_leaf", socket_leaf,
		    strlen(socket_leaf) + 1);
		niov += 2;
	}
	if (fifos) {
		option(&iov[niov], "fifos", NULL, 0);
		niov += 2;
	}
	if (once) {
		len = snprintf(endpoint, sizeof(endpoint), "%s/%s", to,
		    socket_leaf);
		if (len < 0 || (size_t)len >= sizeof(endpoint))
			errx(1, "socket export path too long");
	}
	if (watch_target != NULL) {
		watch_created = ensure_socket_mountpoint(watch_target);
		if (realpath(watch_target, watch) == NULL) {
			error = errno;
			if (watch_created)
				unlink(watch_target);

			errno = error;
			err(1, "%s", watch_target);
		}
		if (!once) {
			option(&iov[niov], "watch_target", watch, strlen(watch) + 1);
			niov += 2;
		}
	}
	if (nmount(iov, niov, flags) == -1) {
		error = errno;
		if (watch_created)
			unlink(watch_target);

		errno = error;
		err(1, "mount namefs on %s", to);
	}

	if (once) {
		option(&iov[0], "fstype", "nullfs", sizeof("nullfs"));
		option(&iov[2], "fspath", watch, strlen(watch) + 1);
		option(&iov[4], "target", endpoint, strlen(endpoint) + 1);
		if (nmount(iov, 6, MNT_RDONLY) == -1) {
			error = errno;
			if (unmount(to, 0) == -1)
				warn("rollback unmount %s", to);
			if (watch_created)
				unlink(watch_target);

			errno = error;
			err(1, "mount nullfs on %s", watch);
		}
	}

	return (0);
}
