/*-
 * Copyright (c) 2026 Eduard Siboshvili
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/fcntl.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include <security/mac/mac_framework.h>

#include "namefs_impl.h"

#define NAMEFS_MAX_DEPTH 64

struct namefs_node {
	struct vnode *backing;
	struct vnode *parent;
	size_t len;
	unsigned int depth;
	char name[];
};

static struct vop_vector namefs_vnodeops;

int
namefs_resolve(struct vnode *dir, const char *name, struct vnode **vpp)
{
	struct nameidata nd;
	int error;

	*vpp = NULL;
	vref(dir);
	/* namei consumes the starting directory reference. */
	NDINIT_ATVP(&nd, LOOKUP, NOFOLLOW | NOCROSSMOUNT | LOCKLEAF |
	    LOCKSHARED, UIO_SYSSPACE, name, dir);
	error = namei(&nd);
	if (error != 0)
		return (error);

	NDFREE_PNBUF(&nd);
	*vpp = nd.ni_vp;
	return (0);
}

/* Returns a referenced, locked backing vnode. Only root is replaceable. */
static int
namefs_backing_lock(struct vnode *vp, struct vnode **vpp, int flags)
{
	struct namefs_mount *nm;
	struct namefs_node *node;
	struct vnode *backing;
	int error;

	ASSERT_VOP_LOCKED(vp, __func__);
	node = vp->v_data;
	if (node == NULL)
		return (ENOENT);

	if (node->backing != NULL) {
		backing = node->backing;
		vref(backing);
		error = vn_lock(backing, flags);
		if (error != 0) {
			vrele(backing);
			return (error);
		}

		*vpp = backing;
		return (0);
	}

	nm = vp->v_mount->mnt_data;
	error = namefs_resolve(nm->anchor, nm->leaf, &backing);
	if (error != 0)
		return (error);

	if (backing->v_type != VDIR || backing->v_mount != nm->lower ||
	    backing->v_mountedhere != NULL ||
	    backing == vp->v_mount->mnt_vnodecovered) {
		vput(backing);
		return (ENOTDIR);
	}

	*vpp = backing;
	return (0);
}

static int
namefs_backing(struct vnode *vp, struct vnode **vpp)
{
	return (namefs_backing_lock(vp, vpp, LK_SHARED));
}

static bool
namefs_writable(struct vnode *vp)
{
	return (vp->v_type == VREG &&
	    (vp->v_mount->mnt_flag & MNT_RDONLY) == 0);
}

/* backing is unlocked; the caller retains its own references. */
int
namefs_alloc(struct mount *mp, struct vnode *backing, struct vnode *parent,
    __enum_uint8(vtype) type, const char *name, size_t len, struct vnode **vpp)
{
	struct namefs_node *node;
	struct vnode *vp;
	int error;

	node = malloc(sizeof(*node) + len + 1, M_NAMEFS, M_WAITOK | M_ZERO);
	node->backing = backing;
	node->parent = parent;
	node->len = len;
	if (parent != NULL)
		node->depth = ((struct namefs_node *)parent->v_data)->depth + 1;

	if (len != 0)
		memcpy(node->name, name, len);

	error = getnewvnode("namefs", mp, &namefs_vnodeops, &vp);
	if (error != 0) {
		free(node, M_NAMEFS);
		return (error);
	}

	vn_lock(vp, LK_EXCLUSIVE | LK_RETRY);
	vp->v_type = type;
	if (parent == NULL)
		vp->v_vflag |= VV_ROOT;

	error = insmntque1(vp, mp);
	if (error != 0) {
		free(node, M_NAMEFS);
		vgone(vp);
		vput(vp);
		return (error);
	}

	if (parent != NULL)
		vref(parent);

	if (backing != NULL)
		vref(backing);

	vp->v_data = node;
	vn_set_state(vp, VSTATE_CONSTRUCTED);
	*vpp = vp;
	return (0);
}

static int
namefs_lookup(struct vop_lookup_args *ap)
{
	struct componentname *cnp;
	struct namefs_node *node;
	struct namefs_mount *nm;
	struct vnode *dvp, *dir, *backing, *parent;
	__enum_uint8(vtype) type;
	char name[NAME_MAX + 1];
	int error, mode;

	dvp = ap->a_dvp;
	cnp = ap->a_cnp;
	node = dvp->v_data;
	*ap->a_vpp = NULL;
	if (node == NULL)
		return (ENOENT);

	if (cnp->cn_nameiop != LOOKUP && (cnp->cn_flags & ISLASTCN) != 0)
		return (EROFS);

	error = VOP_ACCESS(dvp, VEXEC, cnp->cn_cred, curthread);
	if (error != 0)
		return (error);

	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		vref(dvp);
		*ap->a_vpp = dvp;
		return (0);
	}

	if ((cnp->cn_flags & ISDOTDOT) != 0) {
		parent = node->parent;
		if (parent == NULL)
			return (ENOENT);

		vref(parent);
		mode = VOP_ISLOCKED(dvp);
		VOP_UNLOCK(dvp);
		error = vn_lock(parent, LK_EXCLUSIVE);
		vn_lock(dvp, mode | LK_RETRY);
		if (error != 0 || VN_IS_DOOMED(dvp)) {
			if (error == 0)
				vput(parent);
			else
				vrele(parent);

			return (ENOENT);
		}

		*ap->a_vpp = parent;
		return (0);
	}

	if (node->depth >= NAMEFS_MAX_DEPTH)
		return (ELOOP);

	if (cnp->cn_namelen == 0 || cnp->cn_namelen > NAME_MAX)
		return (ENAMETOOLONG);

	memcpy(name, cnp->cn_nameptr, cnp->cn_namelen);
	name[cnp->cn_namelen] = '\0';
	nm = dvp->v_mount->mnt_data;
	if (nm->socket_leaf[0] != '\0' &&
	    strcmp(name, nm->socket_leaf) != 0)
		return (ENOENT);

	error = namefs_backing(dvp, &dir);
	if (error != 0)
		return (error);

	VOP_UNLOCK(dir);
	error = namefs_resolve(dir, name, &backing);
	vrele(dir);
	if (error != 0)
		return (error);

	type = backing->v_type;
	if (nm->socket_leaf[0] != '\0' && type != VSOCK &&
	    (type != VFIFO || !nm->fifos)) {
		vput(backing);
		return (ENOENT);
	}

	/* Socket and FIFO state share storage with v_mountedhere. */
	if ((type != VDIR && type != VREG &&
	    !(((type == VSOCK && nm->sockets) || (type == VFIFO && nm->fifos)) &&
	    (cnp->cn_flags & ISLASTCN) != 0 && cnp->cn_nameiop == LOOKUP)) ||
	    ((vn_irflag_read(backing) & VIRF_MOUNTPOINT) != 0) ||
	    backing == dvp->v_mount->mnt_vnodecovered ||
	    backing->v_mount != nm->lower) {
		vput(backing);
		return (EOPNOTSUPP);
	}

	/*
	 * Return the native vnode for socket binding or FIFO rendezvous.
	 * Do not publish a NameFS namecache entry for this leaf.
	 */
	if (type == VSOCK || type == VFIFO) {
		if ((cnp->cn_lkflags & LK_TYPE_MASK) == LK_EXCLUSIVE &&
		    VOP_ISLOCKED(backing) != LK_EXCLUSIVE) {
			vn_lock(backing, LK_UPGRADE | LK_RETRY);
			if (VN_IS_DOOMED(backing)) {
				vput(backing);
				return (ENOENT);
			}
		}

		*ap->a_vpp = backing;
		return (0);
	}

	VOP_UNLOCK(backing);
	error = namefs_alloc(dvp->v_mount, backing, dvp, type, name,
	    cnp->cn_namelen, ap->a_vpp);
	vrele(backing);
	return (error);
}

static int
namefs_access(struct vop_access_args *ap)
{
	struct vnode *backing;
	int error;

	if ((ap->a_accmode & (VWRITE | VAPPEND)) != 0 &&
	    !namefs_writable(ap->a_vp))
		return (EROFS);

	if (ap->a_vp->v_type == VREG && (ap->a_accmode & VEXEC) != 0)
		return (EACCES);

	error = namefs_backing(ap->a_vp, &backing);
	if (error != 0)
		return (error);

	error = VOP_ACCESS(backing, ap->a_accmode, ap->a_cred, ap->a_td);
	vput(backing);
	return (error);
}

static int
namefs_getattr(struct vop_getattr_args *ap)
{
	struct vnode *backing;
	int error;

	error = namefs_backing(ap->a_vp, &backing);
	if (error != 0)
		return (error);

#ifdef MAC
	error = mac_vnode_check_stat(ap->a_cred, NOCRED, backing);
#endif
	if (error == 0)
		error = VOP_GETATTR(backing, ap->a_vap, ap->a_cred);
	vput(backing);
	if (error == 0)
		ap->a_vap->va_fsid = ap->a_vp->v_mount->mnt_stat.f_fsid.val[0];

	return (error);
}

static int
namefs_open(struct vop_open_args *ap)
{
	struct vnode *backing;
	accmode_t access;
	int error;
	bool writable;

	writable = namefs_writable(ap->a_vp);
	if ((ap->a_mode & (FWRITE | O_TRUNC)) != 0 && !writable)
		return (EROFS);

	access = 0;
	if ((ap->a_mode & FREAD) != 0 || !writable)
		access |= VREAD;
	if ((ap->a_mode & (FWRITE | O_TRUNC)) != 0)
		access |= VWRITE;
	if ((ap->a_mode & (FWRITE | O_APPEND)) == (FWRITE | O_APPEND))
		access |= VAPPEND;

	error = namefs_backing_lock(ap->a_vp, &backing,
	    writable ? LK_EXCLUSIVE : LK_SHARED);
	if (error != 0)
		return (error);

#ifdef MAC
	error = mac_vnode_check_open(ap->a_cred, backing, access);
#endif
	if (error == 0)
		error = VOP_ACCESS(backing, access, ap->a_cred, ap->a_td);
	if (error == 0 && writable)
		error = VOP_OPEN(backing, ap->a_mode, ap->a_cred, ap->a_td,
		    NULL);

	vput(backing);
	return (error);
}

static int
namefs_close(struct vop_close_args *ap)
{
	struct vnode *backing;
	int error;

	if (!namefs_writable(ap->a_vp))
		return (0);

	error = namefs_backing_lock(ap->a_vp, &backing, LK_EXCLUSIVE);
	if (error != 0)
		return (error);

	error = VOP_CLOSE(backing, ap->a_fflag, ap->a_cred, ap->a_td);
	vput(backing);
	return (error);
}

static int
namefs_add_writecount(struct vop_add_writecount_args *ap)
{
	struct vnode *vp, *backing;
	int error;

	vp = ap->a_vp;
	if (!namefs_writable(vp))
		return (EROFS);

	error = namefs_backing_lock(vp, &backing, LK_EXCLUSIVE);
	if (error != 0)
		return (error);

	error = VOP_ADD_WRITECOUNT(backing, ap->a_inc);
	if (error == 0)
		atomic_add_int(&vp->v_writecount, ap->a_inc);
	vput(backing);
	return (error);
}

static int
namefs_getwritemount(struct vop_getwritemount_args *ap)
{
	struct namefs_node *node;
	struct vnode *vp, *backing;
	int error;

	vp = ap->a_vp;
	*ap->a_mpp = NULL;
	VI_LOCK(vp);
	node = vp->v_data;
	backing = node != NULL ? node->backing : NULL;
	if (backing != NULL)
		vholdnz(backing);
	VI_UNLOCK(vp);

	if (backing == NULL)
		return (0);

	error = VOP_GETWRITEMOUNT(backing, ap->a_mpp);
	vdrop(backing);
	return (error);
}

static int
namefs_write(struct vop_write_args *ap)
{
	struct vnode *backing;
	int error;

	if (!namefs_writable(ap->a_vp))
		return (EROFS);

	error = namefs_backing_lock(ap->a_vp, &backing, LK_EXCLUSIVE);
	if (error != 0)
		return (error);

#ifdef MAC
	error = mac_vnode_check_write(curthread->td_ucred, ap->a_cred,
	    backing);
#endif
	if (error == 0)
		error = VOP_WRITE(backing, ap->a_uio, ap->a_ioflag, ap->a_cred);
	vput(backing);
	return (error);
}

static int
namefs_setattr(struct vop_setattr_args *ap)
{
	const struct vattr *va;
	struct vattr lower;
	struct vnode *backing;
	bool mode, size, times;
	int error;

	if (!namefs_writable(ap->a_vp))
		return (EROFS);

	va = ap->a_vap;
	mode = va->va_mode != (u_short)VNOVAL;
	size = va->va_size != VNOVAL;
	times = va->va_atime.tv_sec != VNOVAL ||
	    va->va_mtime.tv_sec != VNOVAL;
	if ((!mode && !size && !times) ||
	    va->va_uid != (uid_t)VNOVAL || va->va_gid != (gid_t)VNOVAL ||
	    va->va_flags != (u_long)VNOVAL)
		return (EOPNOTSUPP);

	/* FreeBSD utimes can move birthtime back along with mtime. */
	if (va->va_birthtime.tv_sec != VNOVAL &&
	    (va->va_mtime.tv_sec == VNOVAL ||
	    va->va_birthtime.tv_sec != va->va_mtime.tv_sec ||
	    va->va_birthtime.tv_nsec != va->va_mtime.tv_nsec))
		return (EOPNOTSUPP);

	VATTR_NULL(&lower);
	lower.va_size = va->va_size;
	lower.va_mode = va->va_mode;
	lower.va_atime = va->va_atime;
	lower.va_mtime = va->va_mtime;
	lower.va_birthtime = va->va_birthtime;
	lower.va_vaflags = va->va_vaflags & (VA_SYNC | VA_UTIMES_NULL);
	error = namefs_backing_lock(ap->a_vp, &backing, LK_EXCLUSIVE);
	if (error != 0)
		return (error);

#ifdef MAC
	if (size)
		error = mac_vnode_check_write(curthread->td_ucred, ap->a_cred,
		    backing);
	if (error == 0 && mode)
		error = mac_vnode_check_setmode(ap->a_cred, backing,
		    lower.va_mode);
	if (error == 0 && times)
		error = mac_vnode_check_setutimes(ap->a_cred, backing,
		    lower.va_atime, lower.va_mtime);
#endif
	if (error == 0)
		error = VOP_SETATTR(backing, &lower, ap->a_cred);

	vput(backing);
	return (error);
}

static int
namefs_fsync(struct vop_fsync_args *ap)
{
	struct vnode *backing;
	int error;

	if (!namefs_writable(ap->a_vp))
		return (0);

	error = namefs_backing_lock(ap->a_vp, &backing, LK_EXCLUSIVE);
	if (error != 0)
		return (error);

	error = VOP_FSYNC(backing, ap->a_waitfor, ap->a_td);
	vput(backing);
	return (error);
}

static int
namefs_read(struct vop_read_args *ap)
{
	struct vnode *backing;
	int error;

	if (ap->a_vp->v_type != VREG)
		return (EISDIR);

	error = namefs_backing(ap->a_vp, &backing);
	if (error != 0)
		return (error);

#ifdef MAC
	error = mac_vnode_check_read(curthread->td_ucred, ap->a_cred, backing);
#endif
	if (error == 0)
		error = VOP_READ(backing, ap->a_uio, ap->a_ioflag, ap->a_cred);

	vput(backing);
	return (error);
}

static int
namefs_readdir(struct vop_readdir_args *ap)
{
	struct namefs_mount *nm;
	struct vnode *backing;
	int error;

	nm = ap->a_vp->v_mount->mnt_data;
	if (nm->socket_leaf[0] != '\0')
		return (EOPNOTSUPP);

	error = namefs_backing(ap->a_vp, &backing);
	if (error != 0)
		return (error);

	error = VOP_ACCESS(backing, VREAD, ap->a_cred, curthread);
#ifdef MAC
	if (error == 0)
		error = mac_vnode_check_readdir(ap->a_cred, backing);
#endif
	if (error == 0)
		error = VOP_READDIR(backing, ap->a_uio, ap->a_cred,
		    ap->a_eofflag, ap->a_ncookies, ap->a_cookies);

	vput(backing);
	return (error);
}

static int
namefs_vptocnp(struct vop_vptocnp_args *ap)
{
	struct namefs_node *node;

	node = ap->a_vp->v_data;
	if (node == NULL || node->parent == NULL)
		return (ENOENT);

	if (*ap->a_buflen < node->len)
		return (ENOMEM);

	*ap->a_buflen -= node->len;
	memcpy(ap->a_buf + *ap->a_buflen, node->name, node->len);
	vref(node->parent);
	*ap->a_vpp = node->parent;
	return (0);
}

static int
namefs_inactive(struct vop_inactive_args *ap)
{
	if ((ap->a_vp->v_vflag & VV_ROOT) == 0 || ap->a_vp->v_type == VREG)
		vrecycle(ap->a_vp);

	return (0);
}

static int
namefs_reclaim(struct vop_reclaim_args *ap)
{
	struct namefs_node *node;

	VI_LOCK(ap->a_vp);
	node = ap->a_vp->v_data;
	ap->a_vp->v_data = NULL;
	VI_UNLOCK(ap->a_vp);
	if (node == NULL)
		return (0);

	if (node->backing != NULL)
		vrele(node->backing);

	if (node->parent != NULL)
		vrele(node->parent);

	free(node, M_NAMEFS);
	return (0);
}

static struct vop_vector namefs_vnodeops = {
	.vop_default =	&default_vnodeops,
	.vop_access =	namefs_access,
	.vop_add_writecount =	namefs_add_writecount,
	.vop_close =	namefs_close,
	.vop_fsync =	namefs_fsync,
	.vop_getwritemount =	namefs_getwritemount,
	.vop_getattr =	namefs_getattr,
	.vop_inactive =	namefs_inactive,
	.vop_lookup =	namefs_lookup,
	.vop_open =	namefs_open,
	.vop_read =	namefs_read,
	.vop_readdir =	namefs_readdir,
	.vop_reclaim =	namefs_reclaim,
	.vop_setattr =	namefs_setattr,
	.vop_write =	namefs_write,
	.vop_vptocnp =	namefs_vptocnp,
};
VFS_VOP_VECTOR_REGISTER(namefs_vnodeops);
