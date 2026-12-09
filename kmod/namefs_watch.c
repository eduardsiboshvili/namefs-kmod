/*-
 * Copyright (c) 2026 Eduard Siboshvili
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namei.h>
#include <sys/proc.h>
#include <sys/syscallsubr.h>
#include <sys/taskqueue.h>
#include <sys/vnode.h>

#include <machine/atomic.h>
#include <security/mac/mac_framework.h>

#include "namefs_impl.h"

struct namefs_watch {
	char source_path[MAXPATHLEN];
	char source_dir[MAXPATHLEN];
	char target_path[MAXPATHLEN];
	char target_parent[MAXPATHLEN];
	const char *target_leaf;
	struct taskqueue *watch_queue;
	struct task watch_task;
	struct vnode *placeholder;
	struct vnode *mounted_source;
	fsid_t owned_fsid;
	bool active;
	bool refresh;
	u_int stopping;
};

static int
watch_lookup(const char *path, int flags, struct vnode **vpp)
{
	struct nameidata nd;
	int error;

	*vpp = NULL;
	NDINIT(&nd, LOOKUP, flags | LOCKLEAF | LOCKSHARED, UIO_SYSSPACE, path);
	error = namei(&nd);
	if (error != 0)
		return (error);

	NDFREE_PNBUF(&nd);
	*vpp = nd.ni_vp;
	return (0);
}

static int
watch_lookup_target(struct namefs_watch *w, struct vnode **vpp)
{
	struct nameidata nd;
	struct vnode *parent;
	int error;

	*vpp = NULL;
	error = watch_lookup(w->target_parent, FOLLOW, &parent);
	if (error != 0)
		return (error);

	VOP_UNLOCK(parent);
	/* namei consumes the starting-directory reference. */
	NDINIT_ATVP(&nd, LOOKUP, NOCROSSMOUNT | LOCKLEAF | LOCKSHARED,
	    UIO_SYSSPACE, w->target_leaf, parent);
	error = namei(&nd);
	if (error != 0)
		return (error);

	NDFREE_PNBUF(&nd);
	*vpp = nd.ni_vp;
	return (0);
}

/*
 * The covered socket stays referenced while watched. Read v_mountedhere
 * only if VFS marked it as a mountpoint: otherwise it is the socket PCB.
 */
static int
watch_target_mount(struct namefs_watch *w, struct mount **mpp)
{
	struct vnode *vp;
	int error;

	*mpp = NULL;
	error = watch_lookup_target(w, &vp);
	if (error != 0)
		return (error);

	if (vp != w->placeholder) {
		vput(vp);
		return (ESTALE);
	}
	if ((vn_irflag_read(vp) & VIRF_MOUNTPOINT) != 0) {
		*mpp = vp->v_mountedhere;
		if (*mpp != NULL)
			vfs_ref(*mpp);
	}
	vput(vp);
	return (0);
}

static int
watch_mount(struct namefs_watch *w)
{
	struct mntarg *ma;

	ma = mount_arg(NULL, "fstype", "nullfs", -1);
	ma = mount_arg(ma, "fspath", w->target_path, -1);
	ma = mount_arg(ma, "target", w->source_path, -1);
	return (kernel_mount(ma, MNT_RDONLY));
}

static int
watch_reconcile(struct namefs_watch *w)
{
	struct mount *mp;
	struct vnode *source, *current;
	int error;

	if (w->placeholder == NULL) {
		error = watch_lookup_target(w, &w->placeholder);
		if (error != 0)
			return (error);

		if (w->placeholder->v_type != VSOCK ||
		    w->placeholder->v_unpcb != NULL ||
		    (vn_irflag_read(w->placeholder) & VIRF_MOUNTPOINT) != 0) {
			vput(w->placeholder);
			w->placeholder = NULL;
			return (EINVAL);
		}
		VOP_UNLOCK(w->placeholder);
	}

	error = watch_target_mount(w, &mp);
	if (error != 0)
		return (error);

	if (w->active != (mp != NULL) || (mp != NULL &&
	    bcmp(&w->owned_fsid, &mp->mnt_stat.f_fsid, sizeof(w->owned_fsid)) != 0)) {
		if (mp != NULL)
			vfs_rel(mp);

		return (ESTALE);
	}

	error = watch_lookup(w->source_path, NOFOLLOW, &source);
	if (error != 0 || source->v_type != VSOCK || source == w->placeholder) {
		if (source != NULL)
			vput(source);
		if (mp != NULL)
			vfs_rel(mp);

		return (error != 0 && error != ENOENT ? error : 0);
	}

	VOP_UNLOCK(source);
	if (source == w->mounted_source && !w->refresh) {
		vrele(source);
		if (mp != NULL)
			vfs_rel(mp);

		return (0);
	}

	if (mp != NULL) {
#ifdef MAC
		error = mac_mount_check_unmount(curthread->td_ucred, mp, 0);
		if (error != 0) {
			vfs_rel(mp);
			vrele(source);
			return (error);
		}
#endif
		/* dounmount consumes the reference, including on error. */
		error = dounmount(mp, 0, curthread);
		if (error != 0) {
			vrele(source);
			return (error);
		}

		w->active = false;
		vrele(w->mounted_source);
		w->mounted_source = NULL;
	}

	error = watch_mount(w);
	if (error != 0) {
		vrele(source);
		return (error);
	}

	error = watch_target_mount(w, &mp);
	if (error != 0 || mp == NULL)
		goto lost_mount;
	if (strcmp(mp->mnt_vfc->vfc_name, "nullfs") != 0) {
		vfs_rel(mp);
		goto lost_mount;
	}

	w->owned_fsid = mp->mnt_stat.f_fsid;
	vfs_rel(mp);
	w->active = true;
	w->mounted_source = source;
	error = watch_lookup(w->source_path, NOFOLLOW, &current);
	w->refresh = error != 0 || current != source;
	if (current != NULL)
		vput(current);

	return (0);

lost_mount:
	vrele(source);
	return (ESTALE);
}

/* kern_kevent copies a single change or event into kernel memory. */
static int
watch_copyin(void *arg, struct kevent *kev, int count)
{

	KASSERT(count == 1, ("namefs watch: invalid change count"));
	*kev = *(struct kevent *)arg;
	return (0);
}

static int
watch_copyout(void *arg, struct kevent *kev, int count)
{

	KASSERT(count == 1, ("namefs watch: invalid event count"));
	*(struct kevent *)arg = *kev;
	return (0);
}

static void
watch_run(void *arg, int pending __unused)
{
	struct namefs_watch *w = arg;
	struct thread *td = curthread;
	struct kevent event;
	struct kevent_copyops ops = {
		.arg = &event,
		.k_copyin = watch_copyin,
		.k_copyout = watch_copyout,
		.kevent_size = sizeof(event),
	};
	const struct timespec timeout = { .tv_sec = 1 };
	int dirfd, error, kq;
	bool reconcile;

	dirfd = kq = -1;
	error = kern_openat(td, AT_FDCWD, w->source_dir, UIO_SYSSPACE,
	    O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (error != 0)
		goto out;
	dirfd = td->td_retval[0];

	error = kern_kqueue(td, O_CLOEXEC, false, NULL);
	if (error != 0)
		goto out;
	kq = td->td_retval[0];

	EV_SET(&event, dirfd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
	    NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE, 0, NULL);
	error = kern_kevent(td, kq, 1, 0, &ops, NULL);
	if (error != 0)
		goto out;

	/* Subscribe before the first lookup so an initial bind is not lost. */
	reconcile = true;
	while (atomic_load_acq_int(&w->stopping) == 0) {
		if (reconcile) {
			error = watch_reconcile(w);
			if (error == ESTALE || error == EINVAL)
				break;

			reconcile = error != 0 || w->refresh;
		}

		/* A quiet timeout bounds stop latency; it does not rescan. */
		error = kern_kevent(td, kq, 0, 1, &ops, &timeout);
		if (error == EINTR)
			continue;
		if (error != 0)
			goto out;
		if (td->td_retval[0] == 0)
			continue;
		if ((event.flags & EV_ERROR) != 0)
			goto out;
		if ((event.fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))
		    != 0)
			goto out;
		reconcile = true;
	}
out:
	if (kq != -1)
		kern_close(td, kq);
	if (dirfd != -1)
		kern_close(td, dirfd);
}

int
namefs_watch_start(struct namefs_watch **out, const char *dir,
    const char *leaf, const char *target)
{
	struct namefs_watch *w;
	char *slash;
	int error, len;

	*out = NULL;
	if (target[0] != '/' || strlen(target) >= MNAMELEN)
		return (EINVAL);

	w = malloc(sizeof(*w), M_NAMEFS, M_WAITOK | M_ZERO);
	len = snprintf(w->source_path, sizeof(w->source_path), "%s/%s",
	    dir, leaf);
	if (len < 0 || (size_t)len >= sizeof(w->source_path) ||
	    strcmp(w->source_path, target) == 0) {
		error = EINVAL;
		goto fail;
	}

	strlcpy(w->source_dir, dir, sizeof(w->source_dir));
	strlcpy(w->target_path, target, sizeof(w->target_path));
	w->target_leaf = strrchr(w->target_path, '/') + 1;
	if (w->target_leaf[0] == '\0' || strcmp(w->target_leaf, ".") == 0 ||
	    strcmp(w->target_leaf, "..") == 0) {
		error = EINVAL;
		goto fail;
	}

	strlcpy(w->target_parent, target, sizeof(w->target_parent));
	slash = strrchr(w->target_parent, '/');
	slash[slash == w->target_parent ? 1 : 0] = '\0';

	w->watch_queue = taskqueue_create("namefs_watch", M_WAITOK,
	    taskqueue_thread_enqueue, &w->watch_queue);
	TASK_INIT(&w->watch_task, 0, watch_run, w);
	error = taskqueue_start_threads(&w->watch_queue, 1, PWAIT,
	    "namefs_watch");
	if (error != 0) {
		taskqueue_free(w->watch_queue);
		goto fail;
	}

	*out = w;
	taskqueue_enqueue(w->watch_queue, &w->watch_task);
	return (0);

fail:
	free(w, M_NAMEFS);
	return (error);
}

void
namefs_watch_stop(struct namefs_watch *w)
{

	if (w == NULL)
		return;

	atomic_store_rel_int(&w->stopping, 1);
	taskqueue_drain(w->watch_queue, &w->watch_task);
	taskqueue_free(w->watch_queue);
	if (w->mounted_source != NULL)
		vrele(w->mounted_source);
	if (w->placeholder != NULL)
		vrele(w->placeholder);

	free(w, M_NAMEFS);
}
