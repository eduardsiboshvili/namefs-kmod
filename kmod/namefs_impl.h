/*-
 * Copyright (c) 2026 Eduard Siboshvili
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef _NAMEFS_IMPL_H_
#define _NAMEFS_IMPL_H_

#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/vnode.h>

MALLOC_DECLARE(M_NAMEFS);

struct namefs_watch;

struct namefs_mount {
	struct namefs_watch *watch;
	struct vnode *anchor;
	struct vnode *root;
	__enum_uint8(vtype) type;
	bool sockets;
	bool fifos;
	struct mount *lower;
	struct mount_upper_node upper;
	char leaf[NAME_MAX + 1];
	char socket_leaf[NAME_MAX + 1];
};

int	namefs_resolve(struct vnode *, const char *, struct vnode **);
int	namefs_alloc(struct mount *, struct vnode *, struct vnode *,
	    __enum_uint8(vtype), const char *, size_t, struct vnode **);

int	namefs_watch_start(struct namefs_watch **, const char *, const char *,
	    const char *);
void	namefs_watch_stop(struct namefs_watch *);

#endif /* _NAMEFS_IMPL_H_ */
