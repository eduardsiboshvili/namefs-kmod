/*-
 * Copyright (c) 2026 Eduard Siboshvili
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/jail.h>
#include <sys/priv.h>
#include <sys/vnode.h>

#include "namefs_impl.h"

MALLOC_DEFINE(M_NAMEFS, "namefs", "NameFS mounts and vnodes");

static int
namefs_statfs(struct mount *mp __unused, struct statfs *sbp)
{
	sbp->f_bsize = DEV_BSIZE;
	sbp->f_iosize = PAGE_SIZE;
	return (0);
}

static int
namefs_root(struct mount *mp, int flags, struct vnode **vpp)
{
	struct namefs_mount *nm;
	struct vnode *backing, *root;
	int error;

	nm = mp->mnt_data;
	if (nm->type == VDIR) {
		error = vget(nm->root, flags);
		if (error == 0)
			*vpp = nm->root;

		return (error);
	}

	/* Each crossing selects a generation; open files pin that vnode. */
	error = namefs_resolve(nm->anchor, nm->leaf, &backing);
	if (error != 0)
		return (error);

	if (backing->v_type != VREG || backing->v_mount != nm->lower ||
	    backing->v_mountedhere != NULL || backing == mp->mnt_vnodecovered) {
		vput(backing);
		return (EINVAL);
	}

	VOP_UNLOCK(backing);
	error = namefs_alloc(mp, backing, NULL, VREG, NULL, 0, &root);
	vrele(backing);
	if (error != 0)
		return (error);

	if ((flags & LK_TYPE_MASK) == LK_SHARED)
		VOP_LOCK(root, LK_DOWNGRADE);

	*vpp = root;
	return (0);
}

static int
namefs_mount(struct mount *mp)
{
	struct namefs_mount *nm;
	struct nameidata nd;
	struct vnode *source;
	char *path, *slash, *parent;
	const char *type, *socket_leaf, *watch_target, *source_path;
	int error;
	size_t mountlen;
	bool sockets, fifos;

	if ((mp->mnt_flag & (MNT_ROOTFS | MNT_UPDATE)) != 0)
		return (EOPNOTSUPP);

	if (mp->mnt_vnodecovered == NULL ||
	    (mp->mnt_vnodecovered->v_type != VDIR &&
	    mp->mnt_vnodecovered->v_type != VREG))
		return (ENOTDIR);

	if ((mp->mnt_flag & MNT_RDONLY) == 0 &&
	    mp->mnt_vnodecovered->v_type != VREG)
		return (EOPNOTSUPP);

	sockets = vfs_getopt(mp->mnt_optnew, "sockets", NULL, NULL) == 0;
	fifos = vfs_getopt(mp->mnt_optnew, "fifos", NULL, NULL) == 0;
	if ((sockets || fifos) && mp->mnt_vnodecovered->v_type != VDIR)
		return (EINVAL);

	socket_leaf = NULL;
	if (vfs_getopt(mp->mnt_optnew, "socket_leaf", NULL, NULL) == 0) {
		socket_leaf = vfs_getopts(mp->mnt_optnew, "socket_leaf", &error);
		if (error != 0 || socket_leaf == NULL || !sockets ||
		    socket_leaf[0] == '\0' || strlen(socket_leaf) > NAME_MAX ||
		    strchr(socket_leaf, '/') != NULL ||
		    strcmp(socket_leaf, ".") == 0 ||
		    strcmp(socket_leaf, "..") == 0)
			return (EINVAL);
	}

	watch_target = NULL;
	if (vfs_getopt(mp->mnt_optnew, "watch_target", NULL, NULL) == 0) {
		watch_target = vfs_getopts(mp->mnt_optnew, "watch_target", &error);
		if (error != 0 || watch_target == NULL || socket_leaf == NULL)
			return (EINVAL);
		mountlen = strlen(mp->mnt_stat.f_mntonname);
		if (strncmp(watch_target, mp->mnt_stat.f_mntonname,
		    mountlen) == 0 &&
		    (watch_target[mountlen] == '/' || watch_target[mountlen] == '\0'))
			return (EINVAL);
		if (jailed(curthread->td_ucred))
			return (EPERM);
		error = priv_check(curthread, PRIV_VFS_MOUNT);
		if (error != 0)
			return (error);
	}

	/* vfs_getopts validates string termination. */
	path = vfs_getopts(mp->mnt_optnew, "target", &error);
	if (error != 0 || path == NULL || path[0] != '/')
		return (EINVAL);

	source_path = path;
	path = strdup(path, M_NAMEFS);
	slash = strrchr(path, '/');
	if (slash[1] == '\0' || strlen(slash + 1) > NAME_MAX ||
	    strcmp(slash + 1, ".") == 0 || strcmp(slash + 1, "..") == 0) {
		free(path, M_NAMEFS);
		return (EINVAL);
	}

	nm = malloc(sizeof(*nm), M_NAMEFS, M_WAITOK | M_ZERO);
	nm->type = mp->mnt_vnodecovered->v_type;
	nm->sockets = sockets;
	nm->fifos = fifos;
	if (socket_leaf != NULL)
		strlcpy(nm->socket_leaf, socket_leaf, sizeof(nm->socket_leaf));
	strlcpy(nm->leaf, slash + 1, sizeof(nm->leaf));
	*slash = '\0';
	parent = slash == path ? "/" : path;
	NDINIT(&nd, LOOKUP, FOLLOW | LOCKLEAF | LOCKSHARED, UIO_SYSSPACE,
	    parent);
	error = namei(&nd);
	free(path, M_NAMEFS);
	if (error != 0)
		goto fail_mount;

	NDFREE_PNBUF(&nd);
	nm->anchor = nd.ni_vp;
	type = nm->anchor->v_mount->mnt_vfc->vfc_name;
	if (nm->anchor->v_type != VDIR || nm->anchor == mp->mnt_vnodecovered ||
	    (strcmp(type, "ufs") != 0 && strcmp(type, "zfs") != 0 &&
	    strcmp(type, "tmpfs") != 0)) {
		vput(nm->anchor);
		error = EOPNOTSUPP;
		goto fail_mount;
	}

	nm->lower = vfs_register_upper_from_vp(nm->anchor, mp, &nm->upper);
	VOP_UNLOCK(nm->anchor);
	if (nm->lower == NULL) {
		error = EBUSY;
		goto fail_anchor;
	}

	error = namefs_resolve(nm->anchor, nm->leaf, &source);
	if (error != 0)
		goto fail_dependency;

	if (source->v_type != nm->type || source->v_mount != nm->lower ||
	    source->v_mountedhere != NULL || source == mp->mnt_vnodecovered)
		error = EINVAL;

	vput(source);
	if (error != 0)
		goto fail_dependency;

	mp->mnt_data = nm;
	if (nm->type == VDIR) {
		error = namefs_alloc(mp, NULL, NULL, VDIR, NULL, 0, &nm->root);
		if (error != 0) {
			mp->mnt_data = NULL;
			goto fail_dependency;
		}

		VOP_UNLOCK(nm->root);
	}

	if (watch_target != NULL) {
		error = namefs_watch_start(&nm->watch, source_path,
		    nm->socket_leaf, watch_target);
		if (error != 0) {
			vflush(mp, 1, 0, curthread);
			mp->mnt_data = NULL;
			goto fail_dependency;
		}
	}

	vfs_getnewfsid(mp);
	vfs_mountedfrom(mp, "namefs");
	return (0);

fail_dependency:
	vfs_unregister_upper(nm->lower, &nm->upper);
fail_anchor:
	vrele(nm->anchor);
fail_mount:
	free(nm, M_NAMEFS);
	return (error);
}

static int
namefs_unmount(struct mount *mp, int flags __unused)
{
	struct namefs_mount *nm;
	int error;

	nm = mp->mnt_data;
	/* Do not revoke active logical vnodes in this version. */
	error = vflush(mp, nm->root != NULL ? 1 : 0, 0, curthread);
	if (error != 0)
		return (error);

	namefs_watch_stop(nm->watch);
	vfs_unregister_upper(nm->lower, &nm->upper);
	vrele(nm->anchor);
	mp->mnt_data = NULL;
	free(nm, M_NAMEFS);
	return (0);
}

static struct vfsops namefs_vfsops = {
	.vfs_mount =	namefs_mount,
	.vfs_root =	namefs_root,
	.vfs_statfs =	namefs_statfs,
	.vfs_unmount =	namefs_unmount,
};

VFS_SET(namefs_vfsops, namefs, VFCF_LOOPBACK | VFCF_FILEMOUNT);
