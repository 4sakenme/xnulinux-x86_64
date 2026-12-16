// SPDX-License-Identifier: APSL-2.0
/*
 * tmpfs: a memory file system for the hosted XNU's open-source kernel collection.
 *
 * macOS's own tmpfs is in Apple's prelinked kernel collection only, and the free collection has no file system that
 * lives in memory. Recovery (BaseSystem) needs one: its rc mounts a tmpfs on /System/Volumes/Data, and mount_tmpfs runs
 * kextload when no "tmpfs" is registered, which waits forever with no kext daemon. XnuTmpfs.cpp registers this one
 * when BSD is up.
 *
 * Mount arguments as Apple's mount_tmpfs passes them: { max_pages, max_nodes, case_sensitive } (u64 each).
 *
 * File data goes through the unified buffer cache as on a disk file system: read, write, pagein and pageout are
 * cluster_* calls, and the "disk" (blockmap, strategy) is each file's own array of pages in kernel memory. So read(2),
 * write(2) and mmap(2) see one copy of the data. Everything else (names, attributes, extended attributes, links) is
 * kept in the nodes, under one lock per mount. Advisory locks are the VFS's (vfs_setlocklocal).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/namei.h>
#include <sys/ubc.h>
#include <sys/buf.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/stat.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/xattr.h>
#include <sys/kauth.h>
#include <sys/attr.h>
#include <sys/time.h>
#include <sys/queue.h>
#include <miscfs/specfs/specdev.h>
#include <miscfs/fifofs/fifo.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <libkern/libkern.h>

extern uint64_t max_mem;

#define TMPFS_NAME              "tmpfs"
#define TMPFS_ROOT_FILEID       2
#define TMPFS_XATTR_MAX         (16 * 1024 * 1024)
#define TMPFS_DEFAULT_NODES     1000000

struct tmpfs_args {             /* as mount_tmpfs passes them */
	uint64_t max_pages;
	uint64_t max_nodes;
	uint64_t case_sensitive;
};

struct tmpfs_node;

struct tmpfs_dirent {
	TAILQ_ENTRY(tmpfs_dirent) td_link;
	struct tmpfs_node *td_node;
	uint64_t td_cookie;     /* readdir offset; '.' is 0 and '..' 1 */
	uint32_t td_namelen;
	char td_name[];
};
TAILQ_HEAD(tmpfs_dirhead, tmpfs_dirent);

struct tmpfs_xattr {
	TAILQ_ENTRY(tmpfs_xattr) tx_link;
	char *tx_name;
	size_t tx_namelen;
	uint8_t *tx_value;
	size_t tx_len;
};
TAILQ_HEAD(tmpfs_xattrhead, tmpfs_xattr);

struct tmpfs_node {
	TAILQ_ENTRY(tmpfs_node) tn_all;
	enum vtype tn_type;
	mode_t tn_mode;                 /* permission bits only */
	uid_t tn_uid;
	gid_t tn_gid;
	uint32_t tn_flags;              /* chflags(2) */
	uint32_t tn_nlink;
	uint64_t tn_fileid;
	off_t tn_size;
	struct timespec tn_atime, tn_mtime, tn_ctime, tn_btime, tn_bkuptime;
	dev_t tn_rdev;
	vnode_t tn_vp;
	int tn_hold;                    /* users that dropped the mount lock while holding this node */
	int tn_creating;                /* a thread is in vnode_create for it */
	struct tmpfs_xattrhead tn_xattrs;
	/* VDIR */
	struct tmpfs_node *tn_parent;
	struct tmpfs_dirhead tn_dir;
	uint64_t tn_nextcookie;
	uint32_t tn_entries;
	/* VLNK */
	char *tn_link;
	/* VREG: the "disk" behind the buffer cache, one page each (NULL: zeros) */
	uint8_t **tn_pages;
	uint32_t tn_npages;
};

struct tmpfs_mount {
	lck_mtx_t *tm_lock;             /* names, attributes, node life */
	lck_mtx_t *tm_dlock;            /* tn_pages of every file */
	struct tmpfs_node *tm_root;
	TAILQ_HEAD(, tmpfs_node) tm_nodes;
	uint64_t tm_nextid;
	uint64_t tm_nnodes, tm_maxnodes;
	uint64_t tm_pages, tm_maxpages; /* pages the files' sizes take */
	uint64_t tm_dircount, tm_filecount;
};

static lck_grp_t *tmpfs_lck_grp;
static vfstable_t tmpfs_vfs_handle;

int (**tmpfs_vnodeop_p)(void *);
int (**tmpfs_specop_p)(void *);
int (**tmpfs_fifoop_p)(void *);

#define VTOTM(vp)       ((struct tmpfs_mount *)vfs_fsprivate(vnode_mount(vp)))
#define VTON(vp)        ((struct tmpfs_node *)vnode_fsnode(vp))
#define MPTOTM(mp)      ((struct tmpfs_mount *)vfs_fsprivate(mp))

static void *
tmpfs_zalloc(size_t size)
{
	return kalloc_data(size, Z_WAITOK | Z_ZERO);
}

static void
tmpfs_free(void *p, size_t size)
{
	if (p) {
		kfree_data(p, size);
	}
}

static void
tmpfs_now(struct timespec *ts)
{
	nanotime(ts);
}

static uint64_t
tmpfs_pages_for(off_t size)
{
	return (uint64_t)(round_page_64((uint64_t)size) >> PAGE_SHIFT);
}

static uint8_t
tmpfs_dtype(enum vtype t)
{
	switch (t) {
	case VDIR: return DT_DIR;
	case VREG: return DT_REG;
	case VLNK: return DT_LNK;
	case VCHR: return DT_CHR;
	case VBLK: return DT_BLK;
	case VFIFO: return DT_FIFO;
	case VSOCK: return DT_SOCK;
	default: return DT_UNKNOWN;
	}
}

/* ---- file data (the pages behind the buffer cache) ---- */

/* drop the pages at and past byte 'size' and zero the tail of the last one; called with tm_dlock */
static void
tmpfs_data_truncate(struct tmpfs_node *n, off_t size)
{
	uint32_t keep = (uint32_t)tmpfs_pages_for(size);

	for (uint32_t i = keep; i < n->tn_npages; i++) {
		if (n->tn_pages[i]) {
			tmpfs_free(n->tn_pages[i], PAGE_SIZE);
			n->tn_pages[i] = NULL;
		}
	}
	if ((size & PAGE_MASK) && keep > 0 && keep <= n->tn_npages && n->tn_pages[keep - 1]) {
		size_t off = (size_t)(size & PAGE_MASK);
		bzero(n->tn_pages[keep - 1] + off, PAGE_SIZE - off);
	}
}

static void
tmpfs_data_free(struct tmpfs_node *n)
{
	tmpfs_data_truncate(n, 0);
	tmpfs_free(n->tn_pages, n->tn_npages * sizeof(uint8_t *));
	n->tn_pages = NULL;
	n->tn_npages = 0;
}

/* make room for page index 'idx'; called with tm_dlock */
static int
tmpfs_data_grow(struct tmpfs_node *n, uint32_t idx)
{
	uint32_t want, cap;
	uint8_t **np;

	if (idx < n->tn_npages) {
		return 0;
	}
	want = idx + 1;
	cap = n->tn_npages ? n->tn_npages : 8;
	while (cap < want) {
		if (cap > (UINT32_MAX / 2)) {
			return EFBIG;
		}
		cap *= 2;
	}
	np = tmpfs_zalloc(cap * sizeof(uint8_t *));
	if (np == NULL) {
		return ENOMEM;
	}
	if (n->tn_pages) {
		bcopy(n->tn_pages, np, n->tn_npages * sizeof(uint8_t *));
		tmpfs_free(n->tn_pages, n->tn_npages * sizeof(uint8_t *));
	}
	n->tn_pages = np;
	n->tn_npages = cap;
	return 0;
}

/* copy between a mapped buffer and the file's pages; called with tm_dlock */
static int
tmpfs_data_io(struct tmpfs_node *n, off_t off, uint8_t *buf, size_t len, int is_read)
{
	while (len > 0) {
		uint32_t idx = (uint32_t)(off >> PAGE_SHIFT);
		size_t poff = (size_t)(off & PAGE_MASK);
		size_t chunk = MIN(len, PAGE_SIZE - poff);

		if (is_read) {
			if (idx < n->tn_npages && n->tn_pages[idx]) {
				bcopy(n->tn_pages[idx] + poff, buf, chunk);
			} else {
				bzero(buf, chunk);
			}
		} else {
			int error = tmpfs_data_grow(n, idx);

			if (error) {
				return error;
			}
			if (n->tn_pages[idx] == NULL) {
				n->tn_pages[idx] = tmpfs_zalloc(PAGE_SIZE);
				if (n->tn_pages[idx] == NULL) {
					return ENOMEM;
				}
			}
			bcopy(buf, n->tn_pages[idx] + poff, chunk);
		}
		off += chunk;
		buf += chunk;
		len -= chunk;
	}
	return 0;
}

/* ---- nodes ---- */

static void
tmpfs_xattrs_free(struct tmpfs_node *n)
{
	struct tmpfs_xattr *x;

	while ((x = TAILQ_FIRST(&n->tn_xattrs)) != NULL) {
		TAILQ_REMOVE(&n->tn_xattrs, x, tx_link);
		tmpfs_free(x->tx_name, x->tx_namelen + 1);
		tmpfs_free(x->tx_value, x->tx_len);
		tmpfs_free(x, sizeof(*x));
	}
}

static void
tmpfs_node_destroy(struct tmpfs_mount *tm, struct tmpfs_node *n)
{
	TAILQ_REMOVE(&tm->tm_nodes, n, tn_all);
	tm->tm_nnodes--;
	if (n->tn_type == VDIR) {
		tm->tm_dircount--;
	} else {
		tm->tm_filecount--;
	}
	if (n->tn_type == VREG) {
		tm->tm_pages -= tmpfs_pages_for(n->tn_size);
		lck_mtx_lock(tm->tm_dlock);
		tmpfs_data_free(n);
		lck_mtx_unlock(tm->tm_dlock);
	}
	if (n->tn_link) {
		tmpfs_free(n->tn_link, (size_t)n->tn_size + 1);
	}
	tmpfs_xattrs_free(n);
	tmpfs_free(n, sizeof(*n));
}

/* free a node nobody can reach any more; called with tm_lock */
static void
tmpfs_node_maybe_free(struct tmpfs_mount *tm, struct tmpfs_node *n)
{
	if (n->tn_nlink == 0 && n->tn_vp == NULLVP && n->tn_hold == 0 && !n->tn_creating && n != tm->tm_root) {
		tmpfs_node_destroy(tm, n);
	}
}

static struct tmpfs_node *
tmpfs_node_alloc(struct tmpfs_mount *tm, enum vtype type, mode_t mode, uid_t uid, gid_t gid)
{
	struct tmpfs_node *n;

	if (tm->tm_nnodes >= tm->tm_maxnodes) {
		return NULL;
	}
	n = tmpfs_zalloc(sizeof(*n));
	if (n == NULL) {
		return NULL;
	}
	n->tn_type = type;
	n->tn_mode = mode & ALLPERMS;
	n->tn_uid = uid;
	n->tn_gid = gid;
	n->tn_fileid = tm->tm_nextid++;
	TAILQ_INIT(&n->tn_xattrs);
	TAILQ_INIT(&n->tn_dir);
	n->tn_nextcookie = 2;
	tmpfs_now(&n->tn_btime);
	n->tn_atime = n->tn_mtime = n->tn_ctime = n->tn_btime;
	TAILQ_INSERT_TAIL(&tm->tm_nodes, n, tn_all);
	tm->tm_nnodes++;
	if (type == VDIR) {
		tm->tm_dircount++;
	} else {
		tm->tm_filecount++;
	}
	return n;
}

/* ---- directories (called with tm_lock) ---- */

static struct tmpfs_dirent *
tmpfs_dir_find(struct tmpfs_node *dn, const char *name, size_t len)
{
	struct tmpfs_dirent *de;

	TAILQ_FOREACH(de, &dn->tn_dir, td_link) {
		if (de->td_namelen == len && bcmp(de->td_name, name, len) == 0) {
			return de;
		}
	}
	return NULL;
}

static struct tmpfs_dirent *
tmpfs_dir_find_node(struct tmpfs_node *dn, struct tmpfs_node *n, const char *name, size_t len)
{
	struct tmpfs_dirent *de = tmpfs_dir_find(dn, name, len);

	return (de && de->td_node == n) ? de : NULL;
}

static int
tmpfs_dir_add(struct tmpfs_node *dn, struct tmpfs_node *n, const char *name, size_t len)
{
	struct tmpfs_dirent *de;

	if (len == 0 || len > NAME_MAX) {
		return len ? ENAMETOOLONG : EINVAL;
	}
	de = tmpfs_zalloc(sizeof(*de) + len + 1);
	if (de == NULL) {
		return ENOSPC;
	}
	de->td_node = n;
	de->td_namelen = (uint32_t)len;
	bcopy(name, de->td_name, len);
	de->td_cookie = dn->tn_nextcookie++;
	TAILQ_INSERT_TAIL(&dn->tn_dir, de, td_link);
	dn->tn_entries++;
	dn->tn_size = dn->tn_entries;
	tmpfs_now(&dn->tn_mtime);
	dn->tn_ctime = dn->tn_mtime;
	return 0;
}

static void
tmpfs_dir_remove(struct tmpfs_node *dn, struct tmpfs_dirent *de)
{
	TAILQ_REMOVE(&dn->tn_dir, de, td_link);
	dn->tn_entries--;
	dn->tn_size = dn->tn_entries;
	tmpfs_free(de, sizeof(*de) + de->td_namelen + 1);
	tmpfs_now(&dn->tn_mtime);
	dn->tn_ctime = dn->tn_mtime;
}

/* ---- vnodes ---- */

/*
 * The node's vnode with an iocount, made if it has none. Called and returns with tm_lock held; drops it around the
 * calls that can block (vnode_getwithvid, vnode_create), holding the node meanwhile.
 */
static int
tmpfs_getvnode(struct tmpfs_mount *tm, mount_t mp, struct tmpfs_node *n, vnode_t dvp, struct componentname *cnp,
    vnode_t *vpp)
{
	int error = 0;

	*vpp = NULLVP;
	n->tn_hold++;
	for (;;) {
		if (n->tn_vp != NULLVP) {
			vnode_t vp = n->tn_vp;
			uint32_t vid = vnode_vid(vp);

			lck_mtx_unlock(tm->tm_lock);
			error = vnode_getwithvid(vp, vid);
			lck_mtx_lock(tm->tm_lock);
			if (error == 0) {
				*vpp = vp;
				break;
			}
			/* being reclaimed: tmpfs_vnop_reclaim clears tn_vp and wakes us */
			if (n->tn_vp == vp) {
				struct timespec ts = { 0, 10 * 1000 * 1000 };

				(void)msleep(&n->tn_vp, tm->tm_lock, PINOD, "tmpfsvp", &ts);
			}
			error = 0;
			continue;
		}
		if (n->tn_creating) {
			(void)msleep(&n->tn_creating, tm->tm_lock, PINOD, "tmpfsmk", NULL);
			continue;
		}
		n->tn_creating = 1;
		lck_mtx_unlock(tm->tm_lock);

		struct vnode_fsparam vfsp;
		vnode_t vp = NULLVP;

		bzero(&vfsp, sizeof(vfsp));
		vfsp.vnfs_mp = mp;
		vfsp.vnfs_vtype = n->tn_type;
		vfsp.vnfs_str = TMPFS_NAME;
		vfsp.vnfs_dvp = dvp;
		vfsp.vnfs_fsnode = n;
		switch (n->tn_type) {
		case VCHR:
		case VBLK:
			vfsp.vnfs_vops = tmpfs_specop_p;
			vfsp.vnfs_rdev = n->tn_rdev;
			break;
		case VFIFO:
			vfsp.vnfs_vops = tmpfs_fifoop_p;
			break;
		default:
			vfsp.vnfs_vops = tmpfs_vnodeop_p;
			break;
		}
		vfsp.vnfs_markroot = (n == tm->tm_root);
		vfsp.vnfs_filesize = (n->tn_type == VREG) ? n->tn_size : 0;
		vfsp.vnfs_cnp = (dvp != NULLVP) ? cnp : NULL;
		vfsp.vnfs_flags = VNFS_ADDFSREF;
		if (vfsp.vnfs_cnp == NULL || !(cnp->cn_flags & MAKEENTRY)) {
			vfsp.vnfs_flags |= VNFS_NOCACHE;
		}
		error = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &vfsp, &vp);

		lck_mtx_lock(tm->tm_lock);
		n->tn_creating = 0;
		wakeup(&n->tn_creating);
		if (error == 0) {
			n->tn_vp = vp;
			*vpp = vp;
		}
		break;
	}
	n->tn_hold--;
	tmpfs_node_maybe_free(tm, n);
	return error;
}

/* ---- vfs operations ---- */

static int
tmpfs_vfs_mount(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
#pragma unused(devvp)
	struct tmpfs_args args;
	struct tmpfs_mount *tm;
	kauth_cred_t cred = vfs_context_ucred(ctx);
	int error;

	if (vfs_isupdate(mp)) {
		return 0;
	}
	bzero(&args, sizeof(args));
	if (data != USER_ADDR_NULL) {
		error = copyin(data, &args, sizeof(args));
		if (error) {
			return error;
		}
	}
	tm = tmpfs_zalloc(sizeof(*tm));
	if (tm == NULL) {
		return ENOMEM;
	}
	tm->tm_lock = lck_mtx_alloc_init(tmpfs_lck_grp, LCK_ATTR_NULL);
	tm->tm_dlock = lck_mtx_alloc_init(tmpfs_lck_grp, LCK_ATTR_NULL);
	TAILQ_INIT(&tm->tm_nodes);
	tm->tm_nextid = TMPFS_ROOT_FILEID;
	tm->tm_maxpages = args.max_pages ? args.max_pages : (max_mem / 2) >> PAGE_SHIFT;
	tm->tm_maxnodes = args.max_nodes ? args.max_nodes : TMPFS_DEFAULT_NODES;

	tm->tm_root = tmpfs_node_alloc(tm, VDIR, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH,
	    kauth_cred_getuid(cred), kauth_cred_getgid(cred));
	if (tm->tm_root == NULL) {
		lck_mtx_free(tm->tm_lock, tmpfs_lck_grp);
		lck_mtx_free(tm->tm_dlock, tmpfs_lck_grp);
		tmpfs_free(tm, sizeof(*tm));
		return ENOMEM;
	}
	tm->tm_root->tn_parent = tm->tm_root;
	tm->tm_root->tn_nlink = 2;

	vfs_setfsprivate(mp, tm);
	vfs_getnewfsid(mp);
	vfs_setlocklocal(mp);
	vfs_setflags(mp, MNT_LOCAL | MNT_DOVOLFS);
	strlcpy(vfs_statfs(mp)->f_mntfromname, TMPFS_NAME, MAXPATHLEN);
	return 0;
}

static int
tmpfs_vfs_start(mount_t mp, int flags, vfs_context_t ctx)
{
#pragma unused(mp, flags, ctx)
	return 0;
}

static int
tmpfs_vfs_unmount(mount_t mp, int mntflags, vfs_context_t ctx)
{
#pragma unused(ctx)
	struct tmpfs_mount *tm = MPTOTM(mp);
	struct tmpfs_node *n;
	struct tmpfs_dirent *de;
	int error;

	error = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);
	if (error) {
		return error;
	}
	lck_mtx_lock(tm->tm_lock);
	TAILQ_FOREACH(n, &tm->tm_nodes, tn_all) {
		while ((de = TAILQ_FIRST(&n->tn_dir)) != NULL) {
			TAILQ_REMOVE(&n->tn_dir, de, td_link);
			tmpfs_free(de, sizeof(*de) + de->td_namelen + 1);
		}
	}
	while ((n = TAILQ_FIRST(&tm->tm_nodes)) != NULL) {
		tmpfs_node_destroy(tm, n);
	}
	lck_mtx_unlock(tm->tm_lock);
	vfs_setfsprivate(mp, NULL);
	lck_mtx_free(tm->tm_lock, tmpfs_lck_grp);
	lck_mtx_free(tm->tm_dlock, tmpfs_lck_grp);
	tmpfs_free(tm, sizeof(*tm));
	return 0;
}

static int
tmpfs_vfs_root(mount_t mp, vnode_t *vpp, vfs_context_t ctx)
{
#pragma unused(ctx)
	struct tmpfs_mount *tm = MPTOTM(mp);
	int error;

	lck_mtx_lock(tm->tm_lock);
	error = tmpfs_getvnode(tm, mp, tm->tm_root, NULLVP, NULL, vpp);
	lck_mtx_unlock(tm->tm_lock);
	return error;
}

static int
tmpfs_vfs_getattr(mount_t mp, struct vfs_attr *fsap, vfs_context_t ctx)
{
#pragma unused(ctx)
	struct tmpfs_mount *tm = MPTOTM(mp);
	uint64_t used, nodes;

	lck_mtx_lock(tm->tm_lock);
	used = tm->tm_pages;
	nodes = tm->tm_nnodes;
	VFSATTR_RETURN(fsap, f_objcount, nodes);
	VFSATTR_RETURN(fsap, f_filecount, tm->tm_filecount);
	VFSATTR_RETURN(fsap, f_dircount, tm->tm_dircount);
	VFSATTR_RETURN(fsap, f_create_time, tm->tm_root->tn_btime);
	VFSATTR_RETURN(fsap, f_modify_time, tm->tm_root->tn_mtime);
	lck_mtx_unlock(tm->tm_lock);

	VFSATTR_RETURN(fsap, f_maxobjcount, tm->tm_maxnodes);
	VFSATTR_RETURN(fsap, f_bsize, PAGE_SIZE);
	VFSATTR_RETURN(fsap, f_iosize, 1024 * 1024);
	VFSATTR_RETURN(fsap, f_blocks, tm->tm_maxpages);
	VFSATTR_RETURN(fsap, f_bfree, used < tm->tm_maxpages ? tm->tm_maxpages - used : 0);
	VFSATTR_RETURN(fsap, f_bavail, used < tm->tm_maxpages ? tm->tm_maxpages - used : 0);
	VFSATTR_RETURN(fsap, f_bused, used);
	VFSATTR_RETURN(fsap, f_files, tm->tm_maxnodes);
	VFSATTR_RETURN(fsap, f_ffree, nodes < tm->tm_maxnodes ? tm->tm_maxnodes - nodes : 0);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	VFSATTR_RETURN(fsap, f_signature, 0x746d);     /* "tm" */

	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *c = &fsap->f_capabilities;

		c->capabilities[VOL_CAPABILITIES_FORMAT] =
		    VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS | VOL_CAP_FMT_HARDLINKS |
		    VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_HIDDEN_FILES;
		c->capabilities[VOL_CAPABILITIES_INTERFACES] =
		    VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK | VOL_CAP_INT_EXTENDED_ATTR;
		c->capabilities[VOL_CAPABILITIES_RESERVED1] = 0;
		c->capabilities[VOL_CAPABILITIES_RESERVED2] = 0;
		c->valid[VOL_CAPABILITIES_FORMAT] = 0xffffffff;
		c->valid[VOL_CAPABILITIES_INTERFACES] = 0xffffffff;
		c->valid[VOL_CAPABILITIES_RESERVED1] = 0;
		c->valid[VOL_CAPABILITIES_RESERVED2] = 0;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_attributes)) {
		vol_attributes_attr_t *a = &fsap->f_attributes;

		a->validattr.commonattr = ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_FSID | ATTR_CMN_OBJTYPE |
		    ATTR_CMN_OBJTAG | ATTR_CMN_OBJID | ATTR_CMN_OBJPERMANENTID | ATTR_CMN_PAROBJID | ATTR_CMN_CRTIME |
		    ATTR_CMN_MODTIME | ATTR_CMN_CHGTIME | ATTR_CMN_ACCTIME | ATTR_CMN_BKUPTIME | ATTR_CMN_OWNERID |
		    ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_USERACCESS | ATTR_CMN_FILEID |
		    ATTR_CMN_PARENTID;
		a->validattr.volattr = ATTR_VOL_FSTYPE | ATTR_VOL_SIGNATURE | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE |
		    ATTR_VOL_SPACEAVAIL | ATTR_VOL_IOBLOCKSIZE | ATTR_VOL_OBJCOUNT | ATTR_VOL_FILECOUNT |
		    ATTR_VOL_DIRCOUNT | ATTR_VOL_MAXOBJCOUNT | ATTR_VOL_MOUNTPOINT | ATTR_VOL_NAME |
		    ATTR_VOL_MOUNTFLAGS | ATTR_VOL_MOUNTEDDEVICE | ATTR_VOL_CAPABILITIES | ATTR_VOL_ATTRIBUTES |
		    ATTR_VOL_INFO;
		a->validattr.dirattr = ATTR_DIR_LINKCOUNT | ATTR_DIR_ENTRYCOUNT | ATTR_DIR_MOUNTSTATUS;
		a->validattr.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE |
		    ATTR_FILE_IOBLOCKSIZE | ATTR_FILE_DEVTYPE | ATTR_FILE_DATALENGTH | ATTR_FILE_DATAALLOCSIZE;
		a->validattr.forkattr = 0;
		a->nativeattr = a->validattr;
		VFSATTR_SET_SUPPORTED(fsap, f_attributes);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_vol_name) && fsap->f_vol_name) {
		strlcpy(fsap->f_vol_name, TMPFS_NAME, MAXPATHLEN);
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	return 0;
}

static int
tmpfs_vfs_sync(mount_t mp, int waitfor, vfs_context_t ctx)
{
#pragma unused(mp, waitfor, ctx)
	return 0;
}

static int
tmpfs_vfs_vget(mount_t mp, ino64_t ino, vnode_t *vpp, vfs_context_t ctx)
{
#pragma unused(ctx)
	struct tmpfs_mount *tm = MPTOTM(mp);
	struct tmpfs_node *n;
	int error = ENOENT;

	lck_mtx_lock(tm->tm_lock);
	TAILQ_FOREACH(n, &tm->tm_nodes, tn_all) {
		if (n->tn_fileid == (uint64_t)ino) {
			if (n->tn_nlink > 0) {
				error = tmpfs_getvnode(tm, mp, n, NULLVP, NULL, vpp);
			}
			break;
		}
	}
	lck_mtx_unlock(tm->tm_lock);
	return error;
}

static int
tmpfs_vfs_init(struct vfsconf *vfsc)
{
#pragma unused(vfsc)
	return 0;
}

static struct vfsops tmpfs_vfsops = {
	.vfs_mount = tmpfs_vfs_mount,
	.vfs_start = tmpfs_vfs_start,
	.vfs_unmount = tmpfs_vfs_unmount,
	.vfs_root = tmpfs_vfs_root,
	.vfs_getattr = tmpfs_vfs_getattr,
	.vfs_sync = tmpfs_vfs_sync,
	.vfs_vget = tmpfs_vfs_vget,
	.vfs_init = tmpfs_vfs_init,
};

/* ---- vnode operations ---- */

static int
tmpfs_vnop_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp;
	struct componentname *cnp = ap->a_cnp;
	struct tmpfs_mount *tm = VTOTM(dvp);
	struct tmpfs_node *dn = VTON(dvp);
	struct tmpfs_dirent *de;
	int islast = (cnp->cn_flags & ISLASTCN) != 0;
	int error;

	*ap->a_vpp = NULLVP;
	if (dn->tn_type != VDIR) {
		return ENOTDIR;
	}
	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		error = vnode_get(dvp);
		if (error == 0) {
			*ap->a_vpp = dvp;
		}
		return error;
	}
	lck_mtx_lock(tm->tm_lock);
	if (cnp->cn_flags & ISDOTDOT) {
		error = tmpfs_getvnode(tm, vnode_mount(dvp), dn->tn_parent, NULLVP, NULL, ap->a_vpp);
		lck_mtx_unlock(tm->tm_lock);
		return error;
	}
	de = tmpfs_dir_find(dn, cnp->cn_nameptr, cnp->cn_namelen);
	if (de == NULL) {
		lck_mtx_unlock(tm->tm_lock);
		if (islast && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
			return EJUSTRETURN;
		}
		if ((cnp->cn_flags & MAKEENTRY) && cnp->cn_nameiop != CREATE) {
			cache_enter(dvp, NULLVP, cnp);
		}
		return ENOENT;
	}
	error = tmpfs_getvnode(tm, vnode_mount(dvp), de->td_node, dvp, cnp, ap->a_vpp);
	lck_mtx_unlock(tm->tm_lock);
	return error;
}

/* a new node in dvp named by cnp; returns its vnode */
static int
tmpfs_newnode(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap, enum vtype type,
    const char *target, vfs_context_t ctx)
{
	struct tmpfs_mount *tm = VTOTM(dvp);
	struct tmpfs_node *dn = VTON(dvp), *n;
	kauth_cred_t cred = vfs_context_ucred(ctx);
	mode_t mode = VATTR_IS_ACTIVE(vap, va_mode) ? vap->va_mode : (type == VDIR ? 0755 : 0644);
	uid_t uid = VATTR_IS_ACTIVE(vap, va_uid) ? vap->va_uid : kauth_cred_getuid(cred);
	gid_t gid = VATTR_IS_ACTIVE(vap, va_gid) ? vap->va_gid : dn->tn_gid;
	size_t tlen = target ? strlen(target) : 0;
	int error;

	*vpp = NULLVP;
	lck_mtx_lock(tm->tm_lock);
	if (dn->tn_nlink == 0) {
		error = ENOENT;
		goto out;
	}
	if (tmpfs_dir_find(dn, cnp->cn_nameptr, cnp->cn_namelen)) {
		error = EEXIST;
		goto out;
	}
	n = tmpfs_node_alloc(tm, type, mode, uid, gid);
	if (n == NULL) {
		error = ENOSPC;
		goto out;
	}
	if (VATTR_IS_ACTIVE(vap, va_flags)) {
		n->tn_flags = vap->va_flags;
	}
	if ((type == VCHR || type == VBLK) && VATTR_IS_ACTIVE(vap, va_rdev)) {
		n->tn_rdev = vap->va_rdev;
	}
	if (type == VLNK) {
		n->tn_link = tmpfs_zalloc(tlen + 1);
		if (n->tn_link == NULL) {
			error = ENOSPC;
			goto undo;
		}
		bcopy(target, n->tn_link, tlen);
		n->tn_size = (off_t)tlen;
	}
	error = tmpfs_dir_add(dn, n, cnp->cn_nameptr, cnp->cn_namelen);
	if (error) {
		goto undo;
	}
	if (type == VDIR) {
		n->tn_parent = dn;
		n->tn_nlink = 2;
		dn->tn_nlink++;
	} else {
		n->tn_nlink = 1;
	}
	VATTR_SET_SUPPORTED(vap, va_mode);
	VATTR_SET_SUPPORTED(vap, va_uid);
	VATTR_SET_SUPPORTED(vap, va_gid);
	VATTR_SET_SUPPORTED(vap, va_flags);
	VATTR_SET_SUPPORTED(vap, va_rdev);
	error = tmpfs_getvnode(tm, vnode_mount(dvp), n, dvp, cnp, vpp);
	goto out;
undo:
	tmpfs_node_maybe_free(tm, n);   /* nlink 0, no vnode: gone */
out:
	lck_mtx_unlock(tm->tm_lock);
	return error;
}

static int
tmpfs_vnop_create(struct vnop_create_args *ap)
{
	return tmpfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VREG, NULL, ap->a_context);
}

static int
tmpfs_vnop_mknod(struct vnop_mknod_args *ap)
{
	enum vtype type = ap->a_vap->va_type;

	if (type != VCHR && type != VBLK && type != VFIFO && type != VSOCK && type != VREG) {
		return EINVAL;
	}
	return tmpfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, type, NULL, ap->a_context);
}

static int
tmpfs_vnop_mkdir(struct vnop_mkdir_args *ap)
{
	return tmpfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VDIR, NULL, ap->a_context);
}

static int
tmpfs_vnop_symlink(struct vnop_symlink_args *ap)
{
	if (ap->a_target == NULL || strlen(ap->a_target) >= MAXPATHLEN) {
		return ENAMETOOLONG;
	}
	return tmpfs_newnode(ap->a_dvp, ap->a_vpp, ap->a_cnp, ap->a_vap, VLNK, ap->a_target, ap->a_context);
}

static int
tmpfs_vnop_open(struct vnop_open_args *ap)
{
#pragma unused(ap)
	return 0;
}

static int
tmpfs_vnop_close(struct vnop_close_args *ap)
{
#pragma unused(ap)
	return 0;
}

static int
tmpfs_vnop_getattr(struct vnop_getattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);

	lck_mtx_lock(tm->tm_lock);
	VATTR_RETURN(vap, va_rdev, n->tn_rdev);
	VATTR_RETURN(vap, va_nlink, n->tn_nlink);
	VATTR_RETURN(vap, va_total_size, n->tn_size);
	VATTR_RETURN(vap, va_total_alloc, (n->tn_type == VREG) ? (off_t)round_page_64((uint64_t)n->tn_size) : 0);
	VATTR_RETURN(vap, va_data_size, n->tn_size);
	VATTR_RETURN(vap, va_data_alloc, (n->tn_type == VREG) ? (off_t)round_page_64((uint64_t)n->tn_size) : 0);
	VATTR_RETURN(vap, va_iosize, PAGE_SIZE);
	VATTR_RETURN(vap, va_uid, n->tn_uid);
	VATTR_RETURN(vap, va_gid, n->tn_gid);
	VATTR_RETURN(vap, va_mode, n->tn_mode);
	VATTR_RETURN(vap, va_flags, n->tn_flags);
	VATTR_RETURN(vap, va_create_time, n->tn_btime);
	VATTR_RETURN(vap, va_access_time, n->tn_atime);
	VATTR_RETURN(vap, va_modify_time, n->tn_mtime);
	VATTR_RETURN(vap, va_change_time, n->tn_ctime);
	VATTR_RETURN(vap, va_backup_time, n->tn_bkuptime);
	VATTR_RETURN(vap, va_fileid, n->tn_fileid);
	VATTR_RETURN(vap, va_linkid, n->tn_fileid);
	if (n->tn_type == VDIR) {
		VATTR_RETURN(vap, va_parentid, n->tn_parent->tn_fileid);
		VATTR_RETURN(vap, va_nchildren, n->tn_entries);
		VATTR_RETURN(vap, va_dirlinkcount, 1);
	}
	VATTR_RETURN(vap, va_fsid, vfs_statfs(vnode_mount(vp))->f_fsid.val[0]);
	VATTR_RETURN(vap, va_filerev, 0);
	VATTR_RETURN(vap, va_gen, 0);
	VATTR_RETURN(vap, va_encoding, 0x7e);   /* kTextEncodingMacUnicode */
	lck_mtx_unlock(tm->tm_lock);
	return 0;
}

/* set the file's size (truncate or extend); called without tm_lock */
static int
tmpfs_resize(vnode_t vp, struct tmpfs_mount *tm, struct tmpfs_node *n, off_t size)
{
	off_t old;
	uint64_t oldp, newp;

	if (size < 0) {
		return EINVAL;
	}
	lck_mtx_lock(tm->tm_lock);
	old = n->tn_size;
	oldp = tmpfs_pages_for(old);
	newp = tmpfs_pages_for(size);
	if (newp > oldp && tm->tm_pages + (newp - oldp) > tm->tm_maxpages) {
		lck_mtx_unlock(tm->tm_lock);
		return ENOSPC;
	}
	tm->tm_pages = tm->tm_pages - oldp + newp;
	n->tn_size = size;
	tmpfs_now(&n->tn_mtime);
	n->tn_ctime = n->tn_mtime;
	lck_mtx_unlock(tm->tm_lock);

	ubc_setsize(vp, size);
	if (size < old) {
		lck_mtx_lock(tm->tm_dlock);
		tmpfs_data_truncate(n, size);
		lck_mtx_unlock(tm->tm_dlock);
	}
	return 0;
}

static int
tmpfs_vnop_setattr(struct vnop_setattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct vnode_attr *vap = ap->a_vap;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	int error = 0;

	if (VATTR_IS_ACTIVE(vap, va_data_size)) {
		if (n->tn_type == VDIR) {
			return EISDIR;
		}
		if (n->tn_type == VREG) {
			error = tmpfs_resize(vp, tm, n, vap->va_data_size);
			if (error) {
				return error;
			}
		}
		VATTR_SET_SUPPORTED(vap, va_data_size);
	}
	lck_mtx_lock(tm->tm_lock);
	if (VATTR_IS_ACTIVE(vap, va_mode)) {
		n->tn_mode = vap->va_mode & ALLPERMS;
		VATTR_SET_SUPPORTED(vap, va_mode);
	}
	if (VATTR_IS_ACTIVE(vap, va_uid)) {
		n->tn_uid = vap->va_uid;
		VATTR_SET_SUPPORTED(vap, va_uid);
	}
	if (VATTR_IS_ACTIVE(vap, va_gid)) {
		n->tn_gid = vap->va_gid;
		VATTR_SET_SUPPORTED(vap, va_gid);
	}
	if (VATTR_IS_ACTIVE(vap, va_flags)) {
		n->tn_flags = vap->va_flags;
		VATTR_SET_SUPPORTED(vap, va_flags);
	}
	if (VATTR_IS_ACTIVE(vap, va_access_time)) {
		n->tn_atime = vap->va_access_time;
		VATTR_SET_SUPPORTED(vap, va_access_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_modify_time)) {
		n->tn_mtime = vap->va_modify_time;
		VATTR_SET_SUPPORTED(vap, va_modify_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_create_time)) {
		n->tn_btime = vap->va_create_time;
		VATTR_SET_SUPPORTED(vap, va_create_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_backup_time)) {
		n->tn_bkuptime = vap->va_backup_time;
		VATTR_SET_SUPPORTED(vap, va_backup_time);
	}
	if (VATTR_IS_ACTIVE(vap, va_change_time)) {
		n->tn_ctime = vap->va_change_time;
		VATTR_SET_SUPPORTED(vap, va_change_time);
	} else {
		tmpfs_now(&n->tn_ctime);
	}
	lck_mtx_unlock(tm->tm_lock);
	return 0;
}

static int
tmpfs_vnop_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;

	if (vnode_isdir(vp)) {
		return EISDIR;
	}
	if (!vnode_isreg(vp)) {
		return EPERM;
	}
	if (uio_offset(ap->a_uio) < 0) {
		return EINVAL;
	}
	return cluster_read(vp, ap->a_uio, ubc_getsize(vp), ap->a_ioflag);
}

static int
tmpfs_vnop_write(struct vnop_write_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	off_t size, off, end, headoff = 0;
	user_ssize_t resid;
	uint64_t oldp, newp;
	int flags, error;

	if (!vnode_isreg(vp)) {
		return vnode_isdir(vp) ? EISDIR : EPERM;
	}
	lck_mtx_lock(tm->tm_lock);
	size = n->tn_size;
	if (ap->a_ioflag & IO_APPEND) {
		uio_setoffset(uio, size);
	}
	off = uio_offset(uio);
	resid = uio_resid(uio);
	if (off < 0) {
		lck_mtx_unlock(tm->tm_lock);
		return EINVAL;
	}
	if (resid == 0) {
		lck_mtx_unlock(tm->tm_lock);
		return 0;
	}
	end = off + resid;
	oldp = tmpfs_pages_for(size);
	newp = tmpfs_pages_for(MAX(end, size));
	if (newp > oldp && tm->tm_pages + (newp - oldp) > tm->tm_maxpages) {
		lck_mtx_unlock(tm->tm_lock);
		return ENOSPC;
	}
	lck_mtx_unlock(tm->tm_lock);

	flags = ap->a_ioflag & ~(IO_SYNC | IO_UNIT);
	if (off > size) {
		flags |= IO_HEADZEROFILL;
		headoff = size;
	}
	error = cluster_write(vp, uio, size, MAX(end, size), headoff, 0, flags);

	lck_mtx_lock(tm->tm_lock);
	if (uio_offset(uio) > n->tn_size) {
		tm->tm_pages = tm->tm_pages - tmpfs_pages_for(n->tn_size) + tmpfs_pages_for(uio_offset(uio));
		n->tn_size = uio_offset(uio);
	}
	tmpfs_now(&n->tn_mtime);
	n->tn_ctime = n->tn_mtime;
	size = n->tn_size;
	lck_mtx_unlock(tm->tm_lock);
	ubc_setsize(vp, size);
	return error;
}

static int
tmpfs_vnop_pagein(struct vnop_pagein_args *ap)
{
	return cluster_pagein(ap->a_vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size,
	           ubc_getsize(ap->a_vp), ap->a_flags);
}

static int
tmpfs_vnop_pageout(struct vnop_pageout_args *ap)
{
	return cluster_pageout(ap->a_vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size,
	           ubc_getsize(ap->a_vp), ap->a_flags);
}

/* the file's "disk": file offset = disk offset, in the mount's device blocks */
static int
tmpfs_vnop_blockmap(struct vnop_blockmap_args *ap)
{
	int bsize = vfs_devblocksize(vnode_mount(ap->a_vp));

	if (ap->a_bpn) {
		*ap->a_bpn = (daddr64_t)(ap->a_foffset / bsize);
	}
	if (ap->a_run) {
		*ap->a_run = ap->a_size;
	}
	if (ap->a_poff) {
		*(int *)ap->a_poff = 0;
	}
	return 0;
}

static int
tmpfs_vnop_strategy(struct vnop_strategy_args *ap)
{
	buf_t bp = ap->a_bp;
	vnode_t vp = buf_vnode(bp);
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	off_t off = buf_blkno(bp) * (off_t)vfs_devblocksize(vnode_mount(vp));
	caddr_t va = NULL;
	int error;

	error = buf_map(bp, &va);
	if (error == 0) {
		lck_mtx_lock(tm->tm_dlock);
		error = tmpfs_data_io(n, off, (uint8_t *)va, buf_count(bp), (buf_flags(bp) & B_READ) != 0);
		lck_mtx_unlock(tm->tm_dlock);
		buf_unmap(bp);
	}
	if (error) {
		buf_seterror(bp, error);
	}
	buf_setresid(bp, error ? buf_count(bp) : 0);
	buf_biodone(bp);
	return error;
}

static int
tmpfs_vnop_blktooff(struct vnop_blktooff_args *ap)
{
	*ap->a_offset = (off_t)ap->a_lblkno * PAGE_SIZE;
	return 0;
}

static int
tmpfs_vnop_offtoblk(struct vnop_offtoblk_args *ap)
{
	*ap->a_lblkno = (daddr64_t)(ap->a_offset / PAGE_SIZE);
	return 0;
}

static int
tmpfs_vnop_fsync(struct vnop_fsync_args *ap)
{
#pragma unused(ap)
	return 0;
}

static int
tmpfs_vnop_mmap(struct vnop_mmap_args *ap)
{
#pragma unused(ap)
	return 0;
}

static int
tmpfs_vnop_mnomap(struct vnop_mnomap_args *ap)
{
#pragma unused(ap)
	return 0;
}

static int
tmpfs_vnop_ioctl(struct vnop_ioctl_args *ap)
{
#pragma unused(ap)
	return ENOTTY;
}

static int
tmpfs_vnop_select(struct vnop_select_args *ap)
{
#pragma unused(ap)
	return 1;
}

static int
tmpfs_vnop_revoke(struct vnop_revoke_args *ap)
{
	return vn_revoke(ap->a_vp, ap->a_flags, ap->a_context);
}

static int
tmpfs_vnop_remove(struct vnop_remove_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct tmpfs_mount *tm = VTOTM(dvp);
	struct tmpfs_node *dn = VTON(dvp), *n = VTON(vp);
	struct tmpfs_dirent *de;
	int error = 0;

	if (n->tn_type == VDIR) {
		return EPERM;
	}
	if ((ap->a_flags & VNODE_REMOVE_NODELETEBUSY) && vnode_isinuse(vp, 0)) {
		return EBUSY;
	}
	lck_mtx_lock(tm->tm_lock);
	if ((n->tn_flags & (IMMUTABLE | APPEND)) || (dn->tn_flags & APPEND)) {
		error = EPERM;
		goto out;
	}
	de = tmpfs_dir_find_node(dn, n, cnp->cn_nameptr, cnp->cn_namelen);
	if (de == NULL) {
		error = ENOENT;
		goto out;
	}
	tmpfs_dir_remove(dn, de);
	n->tn_nlink--;
	tmpfs_now(&n->tn_ctime);
out:
	lck_mtx_unlock(tm->tm_lock);
	if (error == 0) {
		cache_purge(vp);
	}
	return error;
}

static int
tmpfs_vnop_rmdir(struct vnop_rmdir_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = ap->a_vp;
	struct componentname *cnp = ap->a_cnp;
	struct tmpfs_mount *tm = VTOTM(dvp);
	struct tmpfs_node *dn = VTON(dvp), *n = VTON(vp);
	struct tmpfs_dirent *de;
	int error = 0;

	if (n->tn_type != VDIR) {
		return ENOTDIR;
	}
	if (dvp == vp) {
		return EINVAL;
	}
	lck_mtx_lock(tm->tm_lock);
	if (n->tn_entries != 0) {
		error = ENOTEMPTY;
		goto out;
	}
	if ((n->tn_flags & (IMMUTABLE | APPEND)) || (dn->tn_flags & APPEND)) {
		error = EPERM;
		goto out;
	}
	de = tmpfs_dir_find_node(dn, n, cnp->cn_nameptr, cnp->cn_namelen);
	if (de == NULL) {
		error = ENOENT;
		goto out;
	}
	tmpfs_dir_remove(dn, de);
	dn->tn_nlink--;
	n->tn_nlink = 0;
	tmpfs_now(&n->tn_ctime);
out:
	lck_mtx_unlock(tm->tm_lock);
	if (error == 0) {
		cache_purge(vp);
	}
	return error;
}

static int
tmpfs_vnop_link(struct vnop_link_args *ap)
{
	vnode_t vp = ap->a_vp, tdvp = ap->a_tdvp;
	struct componentname *cnp = ap->a_cnp;
	struct tmpfs_mount *tm = VTOTM(tdvp);
	struct tmpfs_node *n = VTON(vp), *dn = VTON(tdvp);
	int error;

	if (vnode_mount(vp) != vnode_mount(tdvp)) {
		return EXDEV;
	}
	if (n->tn_type == VDIR) {
		return EPERM;
	}
	lck_mtx_lock(tm->tm_lock);
	if (n->tn_flags & (IMMUTABLE | APPEND)) {
		error = EPERM;
	} else if (n->tn_nlink >= LINK_MAX) {
		error = EMLINK;
	} else if (tmpfs_dir_find(dn, cnp->cn_nameptr, cnp->cn_namelen)) {
		error = EEXIST;
	} else {
		error = tmpfs_dir_add(dn, n, cnp->cn_nameptr, cnp->cn_namelen);
		if (error == 0) {
			n->tn_nlink++;
			tmpfs_now(&n->tn_ctime);
		}
	}
	lck_mtx_unlock(tm->tm_lock);
	return error;
}

static int
tmpfs_vnop_rename(struct vnop_rename_args *ap)
{
	vnode_t fdvp = ap->a_fdvp, fvp = ap->a_fvp, tdvp = ap->a_tdvp, tvp = ap->a_tvp;
	struct componentname *fcnp = ap->a_fcnp, *tcnp = ap->a_tcnp;
	struct tmpfs_mount *tm = VTOTM(fdvp);
	struct tmpfs_node *fdn = VTON(fdvp), *fn = VTON(fvp), *tdn = VTON(tdvp);
	struct tmpfs_node *tn = tvp ? VTON(tvp) : NULL, *p;
	struct tmpfs_dirent *fde, *tde = NULL;
	int error = 0;

	if (vnode_mount(fvp) != vnode_mount(tdvp) || (tvp && vnode_mount(tvp) != vnode_mount(tdvp))) {
		return EXDEV;
	}
	lck_mtx_lock(tm->tm_lock);
	fde = tmpfs_dir_find_node(fdn, fn, fcnp->cn_nameptr, fcnp->cn_namelen);
	if (fde == NULL) {
		error = ENOENT;
		goto out;
	}
	if ((fn->tn_flags & (IMMUTABLE | APPEND)) || (fdn->tn_flags & APPEND)) {
		error = EPERM;
		goto out;
	}
	if (tn) {
		tde = tmpfs_dir_find_node(tdn, tn, tcnp->cn_nameptr, tcnp->cn_namelen);
		if (tde == NULL) {
			tn = NULL;      /* gone meanwhile: a plain move */
		} else if (tn == fn) {
			goto out;       /* two links to one file: nothing to do */
		} else if (tn->tn_flags & (IMMUTABLE | APPEND)) {
			error = EPERM;
			goto out;
		} else if (fn->tn_type == VDIR && tn->tn_type != VDIR) {
			error = ENOTDIR;
			goto out;
		} else if (fn->tn_type != VDIR && tn->tn_type == VDIR) {
			error = EISDIR;
			goto out;
		} else if (tn->tn_type == VDIR && tn->tn_entries != 0) {
			error = ENOTEMPTY;
			goto out;
		}
	} else if (tmpfs_dir_find(tdn, tcnp->cn_nameptr, tcnp->cn_namelen)) {
		error = EEXIST;
		goto out;
	}
	if (fn->tn_type == VDIR && fdn != tdn) {
		/* a directory may not move below itself */
		for (p = tdn; ; p = p->tn_parent) {
			if (p == fn) {
				error = EINVAL;
				goto out;
			}
			if (p == tm->tm_root || p->tn_parent == p) {
				break;
			}
		}
	}
	if (tcnp->cn_namelen > NAME_MAX) {
		error = ENAMETOOLONG;
		goto out;
	}
	/* the new name first, so a failure leaves everything as it was */
	error = tmpfs_dir_add(tdn, fn, tcnp->cn_nameptr, tcnp->cn_namelen);
	if (error) {
		goto out;
	}
	if (tn) {
		tmpfs_dir_remove(tdn, tde);
		if (tn->tn_type == VDIR) {
			tn->tn_nlink = 0;
			tdn->tn_nlink--;
		} else {
			tn->tn_nlink--;
		}
		tmpfs_now(&tn->tn_ctime);
	}
	/* tmpfs_dir_add put the new entry last; take the old one out (when the names were equal it is the earlier) */
	tmpfs_dir_remove(fdn, fde);
	if (fn->tn_type == VDIR && fdn != tdn) {
		fdn->tn_nlink--;
		tdn->tn_nlink++;
		fn->tn_parent = tdn;
	}
	tmpfs_now(&fn->tn_ctime);
out:
	lck_mtx_unlock(tm->tm_lock);
	if (error == 0) {
		cache_purge(fvp);
		if (tvp) {
			cache_purge(tvp);
		}
		cache_purge_negatives(tdvp);
	}
	return error;
}

static int
tmpfs_vnop_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	uio_t uio = ap->a_uio;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	struct tmpfs_dirent *de;
	off_t off = uio_offset(uio);
	user_ssize_t room = uio_resid(uio);
	size_t cap, used = 0;
	uint8_t *buf;
	int count = 0, eof = 0, error;

	if (ap->a_flags & (VNODE_READDIR_EXTENDED | VNODE_READDIR_REQSEEKOFF)) {
		return EINVAL;
	}
	if (n->tn_type != VDIR) {
		return ENOTDIR;
	}
	if (off < 0) {
		return EINVAL;
	}
	cap = (size_t)MIN(room, (user_ssize_t)(64 * 1024));
	if (cap < sizeof(struct dirent)) {
		return EINVAL;
	}
	buf = tmpfs_zalloc(cap);
	if (buf == NULL) {
		return ENOMEM;
	}

#define TMPFS_EMIT(ino, type, name, len, next) do { \
	struct dirent *d = (struct dirent *)(void *)(buf + used); \
	uint16_t reclen = (uint16_t)((offsetof(struct dirent, d_name) + (len) + 1 + 3) & ~3); \
	if (used + reclen > cap) \
	        goto full; \
	d->d_ino = (uint32_t)(ino); \
	d->d_reclen = reclen; \
	d->d_type = (type); \
	d->d_namlen = (uint8_t)(len); \
	bcopy((name), d->d_name, (len)); \
	d->d_name[(len)] = '\0'; \
	used += reclen; \
	count++; \
	off = (next); \
} while (0)

	lck_mtx_lock(tm->tm_lock);
	if (off == 0) {
		TMPFS_EMIT(n->tn_fileid, DT_DIR, ".", 1, 1);
	}
	if (off == 1) {
		TMPFS_EMIT(n->tn_parent->tn_fileid, DT_DIR, "..", 2, 2);
	}
	TAILQ_FOREACH(de, &n->tn_dir, td_link) {
		if ((off_t)de->td_cookie < off) {
			continue;
		}
		TMPFS_EMIT(de->td_node->tn_fileid, tmpfs_dtype(de->td_node->tn_type), de->td_name, de->td_namelen,
		    (off_t)de->td_cookie + 1);
	}
	eof = 1;
full:
#undef TMPFS_EMIT
	tmpfs_now(&n->tn_atime);
	lck_mtx_unlock(tm->tm_lock);

	error = used ? uiomove((caddr_t)buf, (int)used, uio) : 0;
	tmpfs_free(buf, cap);
	if (error == 0) {
		uio_setoffset(uio, off);
		if (ap->a_eofflag) {
			*ap->a_eofflag = eof;
		}
		if (ap->a_numdirent) {
			*ap->a_numdirent = count;
		}
	}
	return error;
}

static int
tmpfs_vnop_readlink(struct vnop_readlink_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	char *copy;
	size_t len;
	int error;

	if (n->tn_type != VLNK) {
		return EINVAL;
	}
	lck_mtx_lock(tm->tm_lock);
	len = (size_t)n->tn_size;
	copy = tmpfs_zalloc(len + 1);
	if (copy) {
		bcopy(n->tn_link, copy, len);
	}
	lck_mtx_unlock(tm->tm_lock);
	if (copy == NULL) {
		return ENOMEM;
	}
	error = uiomove(copy, (int)len, ap->a_uio);
	tmpfs_free(copy, len + 1);
	return error;
}

static int
tmpfs_vnop_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = LINK_MAX;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = NAME_MAX;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = PATH_MAX;
		return 0;
	case _PC_PIPE_BUF:
		*ap->a_retval = PIPE_BUF;
		return 0;
	case _PC_CHOWN_RESTRICTED:
	case _PC_NO_TRUNC:
		*ap->a_retval = 200112;
		return 0;
	case _PC_CASE_SENSITIVE:
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	case _PC_XATTR_SIZE_BITS:
		*ap->a_retval = 25;     /* TMPFS_XATTR_MAX */
		return 0;
	default:
		return EINVAL;
	}
}

static int
tmpfs_vnop_inactive(struct vnop_inactive_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	int dead;

	if (n == NULL) {
		return 0;
	}
	lck_mtx_lock(tm->tm_lock);
	dead = (n->tn_nlink == 0);
	lck_mtx_unlock(tm->tm_lock);
	if (dead) {
		vnode_recycle(vp);
	}
	return 0;
}

static int
tmpfs_vnop_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);

	if (tm == NULL) {
		return 0;
	}
	lck_mtx_lock(tm->tm_lock);
	if (n) {
		vnode_clearfsnode(vp);
		if (n->tn_vp == vp) {
			n->tn_vp = NULLVP;
			wakeup(&n->tn_vp);
		}
		tmpfs_node_maybe_free(tm, n);
	}
	lck_mtx_unlock(tm->tm_lock);
	vnode_removefsref(vp);
	return 0;
}

/* ---- extended attributes ---- */

static struct tmpfs_xattr *
tmpfs_xattr_find(struct tmpfs_node *n, const char *name)
{
	struct tmpfs_xattr *x;
	size_t len = strlen(name);

	TAILQ_FOREACH(x, &n->tn_xattrs, tx_link) {
		if (x->tx_namelen == len && bcmp(x->tx_name, name, len) == 0) {
			return x;
		}
	}
	return NULL;
}

static int
tmpfs_vnop_getxattr(struct vnop_getxattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	struct tmpfs_xattr *x;
	uio_t uio = ap->a_uio;
	uint8_t *copy = NULL;
	size_t len = 0, start = 0;
	int error = 0;

	lck_mtx_lock(tm->tm_lock);
	x = tmpfs_xattr_find(n, ap->a_name);
	if (x == NULL) {
		error = ENOATTR;
	} else if (uio == NULL) {
		*ap->a_size = x->tx_len;
	} else {
		start = (size_t)MAX(uio_offset(uio), 0);   /* non-zero only for the resource fork */
		len = (start < x->tx_len) ? x->tx_len - start : 0;
		if (start == 0 && (user_ssize_t)len > uio_resid(uio)) {
			error = ERANGE;
		} else {
			len = (size_t)MIN((user_ssize_t)len, uio_resid(uio));
			copy = len ? tmpfs_zalloc(len) : NULL;
			if (len && copy == NULL) {
				error = ENOMEM;
			} else if (len) {
				bcopy(x->tx_value + start, copy, len);
			}
		}
	}
	lck_mtx_unlock(tm->tm_lock);
	if (error == 0 && uio && len) {
		error = uiomove((caddr_t)copy, (int)len, uio);
	}
	tmpfs_free(copy, len);
	return error;
}

static int
tmpfs_vnop_setxattr(struct vnop_setxattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	struct tmpfs_xattr *x;
	uio_t uio = ap->a_uio;
	size_t start = (size_t)MAX(uio_offset(uio), 0), len = (size_t)uio_resid(uio), total, namelen;
	uint8_t *data = NULL, *val;
	int error;

	if (start + len > TMPFS_XATTR_MAX) {
		return E2BIG;
	}
	if (len) {
		data = tmpfs_zalloc(len);
		if (data == NULL) {
			return ENOMEM;
		}
		error = uiomove((caddr_t)data, (int)len, uio);
		if (error) {
			tmpfs_free(data, len);
			return error;
		}
	}
	lck_mtx_lock(tm->tm_lock);
	x = tmpfs_xattr_find(n, ap->a_name);
	if ((ap->a_options & XATTR_CREATE) && x) {
		error = EEXIST;
		goto out;
	}
	if ((ap->a_options & XATTR_REPLACE) && x == NULL) {
		error = ENOATTR;
		goto out;
	}
	if (x == NULL) {
		namelen = strlen(ap->a_name);
		x = tmpfs_zalloc(sizeof(*x));
		if (x == NULL || (x->tx_name = tmpfs_zalloc(namelen + 1)) == NULL) {
			tmpfs_free(x, sizeof(*x));
			error = ENOMEM;
			goto out;
		}
		bcopy(ap->a_name, x->tx_name, namelen);
		x->tx_namelen = namelen;
		TAILQ_INSERT_TAIL(&n->tn_xattrs, x, tx_link);
	}
	/* the value is replaced, except where the resource fork is written at an offset into what it holds */
	total = (start > 0) ? MAX(x->tx_len, start + len) : len;
	val = total ? tmpfs_zalloc(total) : NULL;
	if (total && val == NULL) {
		error = ENOMEM;
		goto out;
	}
	if (start > 0 && x->tx_value) {
		bcopy(x->tx_value, val, MIN(x->tx_len, total));
	}
	if (len) {
		bcopy(data, val + start, len);
	}
	tmpfs_free(x->tx_value, x->tx_len);
	x->tx_value = val;
	x->tx_len = total;
	tmpfs_now(&n->tn_ctime);
	error = 0;
out:
	lck_mtx_unlock(tm->tm_lock);
	tmpfs_free(data, len);
	return error;
}

static int
tmpfs_vnop_removexattr(struct vnop_removexattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	struct tmpfs_xattr *x;
	int error = 0;

	lck_mtx_lock(tm->tm_lock);
	x = tmpfs_xattr_find(n, ap->a_name);
	if (x == NULL) {
		error = ENOATTR;
	} else {
		TAILQ_REMOVE(&n->tn_xattrs, x, tx_link);
		tmpfs_free(x->tx_name, x->tx_namelen + 1);
		tmpfs_free(x->tx_value, x->tx_len);
		tmpfs_free(x, sizeof(*x));
		tmpfs_now(&n->tn_ctime);
	}
	lck_mtx_unlock(tm->tm_lock);
	return error;
}

static int
tmpfs_vnop_listxattr(struct vnop_listxattr_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct tmpfs_mount *tm = VTOTM(vp);
	struct tmpfs_node *n = VTON(vp);
	struct tmpfs_xattr *x;
	uio_t uio = ap->a_uio;
	size_t total = 0, used = 0;
	char *buf = NULL;
	int error = 0;

	lck_mtx_lock(tm->tm_lock);
	TAILQ_FOREACH(x, &n->tn_xattrs, tx_link) {
		total += x->tx_namelen + 1;
	}
	if (uio == NULL) {
		*ap->a_size = total;
	} else if ((user_ssize_t)total > uio_resid(uio)) {
		error = ERANGE;
	} else if (total) {
		buf = tmpfs_zalloc(total);
		if (buf == NULL) {
			error = ENOMEM;
		} else {
			TAILQ_FOREACH(x, &n->tn_xattrs, tx_link) {
				bcopy(x->tx_name, buf + used, x->tx_namelen);
				used += x->tx_namelen + 1;
			}
		}
	}
	lck_mtx_unlock(tm->tm_lock);
	if (error == 0 && buf) {
		error = uiomove(buf, (int)total, uio);
	}
	tmpfs_free(buf, total);
	return error;
}

/* ---- special files and fifos: the node's attributes here, the I/O in specfs and fifofs ---- */

#define VOPFUNC_T int (*)(void *)

static const struct vnodeopv_entry_desc tmpfs_vnodeop_entries[] = {
	{ &vnop_default_desc, (VOPFUNC_T)vn_default_error },
	{ &vnop_lookup_desc, (VOPFUNC_T)tmpfs_vnop_lookup },
	{ &vnop_create_desc, (VOPFUNC_T)tmpfs_vnop_create },
	{ &vnop_mknod_desc, (VOPFUNC_T)tmpfs_vnop_mknod },
	{ &vnop_open_desc, (VOPFUNC_T)tmpfs_vnop_open },
	{ &vnop_close_desc, (VOPFUNC_T)tmpfs_vnop_close },
	{ &vnop_getattr_desc, (VOPFUNC_T)tmpfs_vnop_getattr },
	{ &vnop_setattr_desc, (VOPFUNC_T)tmpfs_vnop_setattr },
	{ &vnop_read_desc, (VOPFUNC_T)tmpfs_vnop_read },
	{ &vnop_write_desc, (VOPFUNC_T)tmpfs_vnop_write },
	{ &vnop_ioctl_desc, (VOPFUNC_T)tmpfs_vnop_ioctl },
	{ &vnop_select_desc, (VOPFUNC_T)tmpfs_vnop_select },
	{ &vnop_revoke_desc, (VOPFUNC_T)tmpfs_vnop_revoke },
	{ &vnop_mmap_desc, (VOPFUNC_T)tmpfs_vnop_mmap },
	{ &vnop_mnomap_desc, (VOPFUNC_T)tmpfs_vnop_mnomap },
	{ &vnop_fsync_desc, (VOPFUNC_T)tmpfs_vnop_fsync },
	{ &vnop_remove_desc, (VOPFUNC_T)tmpfs_vnop_remove },
	{ &vnop_link_desc, (VOPFUNC_T)tmpfs_vnop_link },
	{ &vnop_rename_desc, (VOPFUNC_T)tmpfs_vnop_rename },
	{ &vnop_mkdir_desc, (VOPFUNC_T)tmpfs_vnop_mkdir },
	{ &vnop_rmdir_desc, (VOPFUNC_T)tmpfs_vnop_rmdir },
	{ &vnop_symlink_desc, (VOPFUNC_T)tmpfs_vnop_symlink },
	{ &vnop_readdir_desc, (VOPFUNC_T)tmpfs_vnop_readdir },
	{ &vnop_readlink_desc, (VOPFUNC_T)tmpfs_vnop_readlink },
	{ &vnop_inactive_desc, (VOPFUNC_T)tmpfs_vnop_inactive },
	{ &vnop_reclaim_desc, (VOPFUNC_T)tmpfs_vnop_reclaim },
	{ &vnop_pathconf_desc, (VOPFUNC_T)tmpfs_vnop_pathconf },
	{ &vnop_pagein_desc, (VOPFUNC_T)tmpfs_vnop_pagein },
	{ &vnop_pageout_desc, (VOPFUNC_T)tmpfs_vnop_pageout },
	{ &vnop_blockmap_desc, (VOPFUNC_T)tmpfs_vnop_blockmap },
	{ &vnop_strategy_desc, (VOPFUNC_T)tmpfs_vnop_strategy },
	{ &vnop_blktooff_desc, (VOPFUNC_T)tmpfs_vnop_blktooff },
	{ &vnop_offtoblk_desc, (VOPFUNC_T)tmpfs_vnop_offtoblk },
	{ &vnop_getxattr_desc, (VOPFUNC_T)tmpfs_vnop_getxattr },
	{ &vnop_setxattr_desc, (VOPFUNC_T)tmpfs_vnop_setxattr },
	{ &vnop_removexattr_desc, (VOPFUNC_T)tmpfs_vnop_removexattr },
	{ &vnop_listxattr_desc, (VOPFUNC_T)tmpfs_vnop_listxattr },
	{ (struct vnodeop_desc *)NULL, (VOPFUNC_T)NULL }
};
static const struct vnodeopv_desc tmpfs_vnodeop_opv_desc = { &tmpfs_vnodeop_p, tmpfs_vnodeop_entries };

static const struct vnodeopv_entry_desc tmpfs_specop_entries[] = {
	{ &vnop_default_desc, (VOPFUNC_T)vn_default_error },
	{ &vnop_lookup_desc, (VOPFUNC_T)spec_lookup },
	{ &vnop_create_desc, (VOPFUNC_T)spec_create },
	{ &vnop_mknod_desc, (VOPFUNC_T)spec_mknod },
	{ &vnop_open_desc, (VOPFUNC_T)spec_open },
	{ &vnop_close_desc, (VOPFUNC_T)spec_close },
	{ &vnop_getattr_desc, (VOPFUNC_T)tmpfs_vnop_getattr },
	{ &vnop_setattr_desc, (VOPFUNC_T)tmpfs_vnop_setattr },
	{ &vnop_read_desc, (VOPFUNC_T)spec_read },
	{ &vnop_write_desc, (VOPFUNC_T)spec_write },
	{ &vnop_ioctl_desc, (VOPFUNC_T)spec_ioctl },
	{ &vnop_select_desc, (VOPFUNC_T)spec_select },
	{ &vnop_revoke_desc, (VOPFUNC_T)spec_revoke },
	{ &vnop_mmap_desc, (VOPFUNC_T)spec_mmap },
	{ &vnop_fsync_desc, (VOPFUNC_T)tmpfs_vnop_fsync },
	{ &vnop_remove_desc, (VOPFUNC_T)spec_remove },
	{ &vnop_link_desc, (VOPFUNC_T)spec_link },
	{ &vnop_rename_desc, (VOPFUNC_T)spec_rename },
	{ &vnop_mkdir_desc, (VOPFUNC_T)spec_mkdir },
	{ &vnop_rmdir_desc, (VOPFUNC_T)spec_rmdir },
	{ &vnop_symlink_desc, (VOPFUNC_T)spec_symlink },
	{ &vnop_readdir_desc, (VOPFUNC_T)spec_readdir },
	{ &vnop_readlink_desc, (VOPFUNC_T)spec_readlink },
	{ &vnop_inactive_desc, (VOPFUNC_T)tmpfs_vnop_inactive },
	{ &vnop_reclaim_desc, (VOPFUNC_T)tmpfs_vnop_reclaim },
	{ &vnop_strategy_desc, (VOPFUNC_T)spec_strategy },
	{ &vnop_pathconf_desc, (VOPFUNC_T)spec_pathconf },
	{ &vnop_getxattr_desc, (VOPFUNC_T)tmpfs_vnop_getxattr },
	{ &vnop_setxattr_desc, (VOPFUNC_T)tmpfs_vnop_setxattr },
	{ &vnop_removexattr_desc, (VOPFUNC_T)tmpfs_vnop_removexattr },
	{ &vnop_listxattr_desc, (VOPFUNC_T)tmpfs_vnop_listxattr },
	{ (struct vnodeop_desc *)NULL, (VOPFUNC_T)NULL }
};
static const struct vnodeopv_desc tmpfs_specop_opv_desc = { &tmpfs_specop_p, tmpfs_specop_entries };

static const struct vnodeopv_entry_desc tmpfs_fifoop_entries[] = {
	{ &vnop_default_desc, (VOPFUNC_T)vn_default_error },
	{ &vnop_lookup_desc, (VOPFUNC_T)fifo_lookup },
	{ &vnop_create_desc, (VOPFUNC_T)fifo_create },
	{ &vnop_mknod_desc, (VOPFUNC_T)fifo_mknod },
	{ &vnop_open_desc, (VOPFUNC_T)fifo_open },
	{ &vnop_close_desc, (VOPFUNC_T)fifo_close },
	{ &vnop_getattr_desc, (VOPFUNC_T)tmpfs_vnop_getattr },
	{ &vnop_setattr_desc, (VOPFUNC_T)tmpfs_vnop_setattr },
	{ &vnop_read_desc, (VOPFUNC_T)fifo_read },
	{ &vnop_write_desc, (VOPFUNC_T)fifo_write },
	{ &vnop_ioctl_desc, (VOPFUNC_T)fifo_ioctl },
	{ &vnop_select_desc, (VOPFUNC_T)fifo_select },
	{ &vnop_revoke_desc, (VOPFUNC_T)fifo_revoke },
	{ &vnop_mmap_desc, (VOPFUNC_T)fifo_mmap },
	{ &vnop_fsync_desc, (VOPFUNC_T)tmpfs_vnop_fsync },
	{ &vnop_remove_desc, (VOPFUNC_T)fifo_remove },
	{ &vnop_link_desc, (VOPFUNC_T)fifo_link },
	{ &vnop_rename_desc, (VOPFUNC_T)fifo_rename },
	{ &vnop_mkdir_desc, (VOPFUNC_T)fifo_mkdir },
	{ &vnop_rmdir_desc, (VOPFUNC_T)fifo_rmdir },
	{ &vnop_symlink_desc, (VOPFUNC_T)fifo_symlink },
	{ &vnop_readdir_desc, (VOPFUNC_T)fifo_readdir },
	{ &vnop_readlink_desc, (VOPFUNC_T)fifo_readlink },
	{ &vnop_inactive_desc, (VOPFUNC_T)tmpfs_vnop_inactive },
	{ &vnop_reclaim_desc, (VOPFUNC_T)tmpfs_vnop_reclaim },
	{ &vnop_strategy_desc, (VOPFUNC_T)fifo_strategy },
	{ &vnop_pathconf_desc, (VOPFUNC_T)fifo_pathconf },
	{ &vnop_getxattr_desc, (VOPFUNC_T)tmpfs_vnop_getxattr },
	{ &vnop_setxattr_desc, (VOPFUNC_T)tmpfs_vnop_setxattr },
	{ &vnop_removexattr_desc, (VOPFUNC_T)tmpfs_vnop_removexattr },
	{ &vnop_listxattr_desc, (VOPFUNC_T)tmpfs_vnop_listxattr },
	{ (struct vnodeop_desc *)NULL, (VOPFUNC_T)NULL }
};
static const struct vnodeopv_desc tmpfs_fifoop_opv_desc = { &tmpfs_fifoop_p, tmpfs_fifoop_entries };

/* ---- registration (XnuTmpfs.cpp, when BSD is up) ---- */

int tmpfs_register(void);
int tmpfs_unregister(void);

int
tmpfs_register(void)
{
	struct vnodeopv_desc *descs[] = {
		(struct vnodeopv_desc *)&tmpfs_vnodeop_opv_desc,
		(struct vnodeopv_desc *)&tmpfs_specop_opv_desc,
		(struct vnodeopv_desc *)&tmpfs_fifoop_opv_desc,
	};
	struct vfs_fsentry vfe;
	int error;

	if (tmpfs_vfs_handle) {
		return 0;
	}
	if (tmpfs_lck_grp == NULL) {
		tmpfs_lck_grp = lck_grp_alloc_init("tmpfs", LCK_GRP_ATTR_NULL);
	}
	bzero(&vfe, sizeof(vfe));
	vfe.vfe_vfsops = &tmpfs_vfsops;
	vfe.vfe_vopcnt = sizeof(descs) / sizeof(descs[0]);
	vfe.vfe_opvdescs = descs;
	strlcpy(vfe.vfe_fsname, TMPFS_NAME, sizeof(vfe.vfe_fsname));
	/*
	 * Not VFS_TBLLOCALVOL: to the VFS that means the mount arguments begin with a device path (VFC_VFSLOCALARGS), and
	 * it would read max_pages as one. The mount says it is local itself (MNT_LOCAL in tmpfs_vfs_mount).
	 */
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLFSNODELOCK | VFS_TBLNOTYPENUM | VFS_TBL64BITREADY |
	    VFS_TBLNATIVEXATTR;
	error = vfs_fsadd(&vfe, &tmpfs_vfs_handle);
	if (error) {
		printf("tmpfs: vfs_fsadd failed: %d\n", error);
		tmpfs_vfs_handle = NULL;
	}
	return error;
}

int
tmpfs_unregister(void)
{
	int error = 0;

	if (tmpfs_vfs_handle) {
		error = vfs_fsremove(tmpfs_vfs_handle);
		if (error == 0) {
			tmpfs_vfs_handle = NULL;
		}
	}
	return error;
}
