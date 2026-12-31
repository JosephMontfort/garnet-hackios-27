/* SPDX-License-Identifier: MIT */
/*
 * /dev/hakios_fp: XNU 12377 FairPlay page-decryption pager driver.
 *
 * Adapted from GIT-LINCC/nx789j-hakios-ios26 (MIT) for Garnet XNU 12377.
 * Registers with XNU's text_crypter_create_hook_set() so unmodified App Store
 * FairPlay-encrypted Mach-O executables and Frameworks (cryptid=1) are
 * decrypted on demand in 4 KiB sub-pages using SUPF v3/v5 page records
 * registered by /hakios/bin/hakios-fpdec.
 *
 * Safety & gating:
 *   - Opt-out boot-args: fp_pager=0 or hakios_fp_pager=0 leaves the hook
 *     unregistered while keeping /dev/hakios_fp and hw.hakios_fp_stats active.
 *   - Root-only (uid 0) device access on /dev/hakios_fp.
 *   - Two-phase lock-free hot path: brief shared rwlock snapshots the 224-byte
 *     HakiosFpPageSnapshot onto stack, drops rwlock, decrypts lock-free with
 *     pure-integer FIPS-197 AES-128 + FairPlay squaring-fold key derivation,
 *     and wipes stack key material with hakios_fp_secure_zero().
 *   - Returns KERN_MEMORY_ERROR on handle/bounds/crypto errors so vm_apple_protect
 *     delivers a clean SIGBUS rather than spinning in KERN_ABORTED retries.
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/page_decrypt.h>
#include <libkern/libkern.h>
#include <mach/kern_return.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/ioccom.h>
#include <sys/ioctl.h>
#include <sys/kauth.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <vm/vm_protos.h>

#include "hakios_fairplay_core.h"
#include "log.h"

#define HAKIOS_IORETURN_NOT_PRIVILEGED ((int)0xE00002C1u)

static lck_grp_t *g_fp_lck_grp;
static lck_rw_t  *g_fp_rwlock;
static HakiosFpRegistry g_fp_reg;
static bool g_fp_ready = false;
static bool g_fp_hook_installed = false;
static uint32_t g_fp_pager_enabled = 1u;
static uint64_t g_fp_crypt_end_count = 0ULL;

static void *
hakios_fp_kalloc_cb(size_t bytes, void *ctx)
{
	(void)ctx;
	if (bytes == 0u || bytes > HAKIOS_FP_MAX_TOTAL_REC_MEM) {
		return NULL;
	}
	return kalloc_data((vm_size_t)bytes, Z_WAITOK);
}

static void
hakios_fp_kfree_cb(void *ptr, size_t bytes, void *ctx)
{
	(void)ctx;
	if (ptr != NULL && bytes > 0u) {
		kfree_data(ptr, (vm_size_t)bytes);
	}
}

static void
hakios_fp_lock_excl_cb(void *ctx)
{
	(void)ctx;
	lck_rw_lock_exclusive(g_fp_rwlock);
}

static void
hakios_fp_unlock_excl_cb(void *ctx)
{
	(void)ctx;
	lck_rw_unlock_exclusive(g_fp_rwlock);
}

static int
hakios_fp_err_to_errno(int32_t rc)
{
	switch (rc) {
	case HAKIOS_FP_OK:
		return 0;
	case HAKIOS_FP_ERR_INVAL:
	case HAKIOS_FP_ERR_FORMAT:
		return EINVAL;
	case HAKIOS_FP_ERR_BOUNDS:
		return E2BIG;
	case HAKIOS_FP_ERR_NOT_FOUND:
		return ENOENT;
	case HAKIOS_FP_ERR_FULL:
		return ENOSPC;
	case HAKIOS_FP_ERR_NOMEM:
		return ENOMEM;
	case HAKIOS_FP_ERR_EXISTS:
		return EEXIST;
	case HAKIOS_FP_ERR_BUSY:
		return EBUSY;
	default:
		return EIO;
	}
}

/* ============================================================================
 * XNU apple_protect_pager Callbacks (Hot Path: 0 alloc, 0 printf, FP_ARITH=0)
 * ============================================================================ */

static int
hakios_fp_page_decrypt(const void *src_vaddr, void *dst_vaddr,
    unsigned long long src_offset, void *crypt_ops)
{
	if (!g_fp_ready || src_vaddr == NULL || dst_vaddr == NULL || crypt_ops == NULL) {
		hakios_fp_note_decrypt_err(NULL, &g_fp_reg.stats);
		return KERN_MEMORY_ERROR;
	}

	uint64_t handle = (uint64_t)(uintptr_t)crypt_ops;
	HakiosFpPageSnapshot snap;

	lck_rw_lock_shared(g_fp_rwlock);
	int32_t rc = hakios_fp_snapshot_page_unlocked(
	    &g_fp_reg, handle, (uint64_t)src_offset, &snap);
	lck_rw_unlock_shared(g_fp_rwlock);

	if (rc == HAKIOS_FP_ERR_UNENCRYPTED) {
		if (dst_vaddr != src_vaddr) {
			memcpy(dst_vaddr, src_vaddr, HAKIOS_FP_PAGE_SIZE);
		}
		return 0;
	}
	if (rc != HAKIOS_FP_OK) {
		hakios_fp_note_decrypt_err(NULL, &g_fp_reg.stats);
		return KERN_MEMORY_ERROR;
	}

	rc = hakios_fp_decrypt_page_with_snap_and_wipe(
	    &snap, (const uint8_t *)src_vaddr, (uint8_t *)dst_vaddr, &g_fp_reg.stats);
	return (rc == HAKIOS_FP_OK) ? 0 : KERN_MEMORY_ERROR;
}

static void
hakios_fp_crypt_end(void *crypt_ops)
{
	(void)crypt_ops;
	(void)__atomic_fetch_add(&g_fp_crypt_end_count, 1ULL, __ATOMIC_RELAXED);
}

static int
hakios_fp_text_crypter_create(struct pager_crypt_info *ci,
    const char *id, void *crypt_data)
{
	if (!g_fp_ready || g_fp_pager_enabled == 0u || ci == NULL ||
	    id == NULL || crypt_data == NULL) {
		return HAKIOS_IORETURN_NOT_PRIVILEGED;
	}
	if (strcmp(id, "com.apple.unfree") != 0) {
		return HAKIOS_IORETURN_NOT_PRIVILEGED;
	}

	const crypt_file_data_t *cd = (const crypt_file_data_t *)crypt_data;
	if (cd->filename == NULL || cd->filename[0] != '/') {
		(void)__atomic_fetch_add(&g_fp_reg.stats.miss_attach, 1ULL, __ATOMIC_RELAXED);
		return HAKIOS_IORETURN_NOT_PRIVILEGED;
	}

	vnode_t vp = NULLVP;
	vfs_context_t vctx = vfs_context_kernel();
	if (vnode_lookup(cd->filename, 0, &vp, vctx) != 0 || vp == NULLVP) {
		(void)__atomic_fetch_add(&g_fp_reg.stats.miss_attach, 1ULL, __ATOMIC_RELAXED);
		return HAKIOS_IORETURN_NOT_PRIVILEGED;
	}

	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_fsid);
	VATTR_WANTED(&va, va_fileid);
	VATTR_WANTED(&va, va_data_size);
	int ga_err = vnode_getattr(vp, &va, vctx);

	int32_t fsid0 = 0;
	uint64_t fileid = 0ULL;
	uint64_t file_size = 0ULL;
	bool attr_ok = false;

	if (ga_err == 0 &&
	    VATTR_IS_SUPPORTED(&va, va_fileid) &&
	    VATTR_IS_SUPPORTED(&va, va_data_size)) {
		if (VATTR_IS_SUPPORTED(&va, va_fsid)) {
			fsid0 = (int32_t)va.va_fsid;
			attr_ok = true;
		} else if (vnode_mount(vp) != NULL) {
			fsid0 = vfs_statfs(vnode_mount(vp))->f_fsid.val[0];
			attr_ok = true;
		}
		fileid = va.va_fileid;
		file_size = va.va_data_size;
	}
	vnode_put(vp);

	if (!attr_ok || fileid == 0ULL) {
		(void)__atomic_fetch_add(&g_fp_reg.stats.miss_attach, 1ULL, __ATOMIC_RELAXED);
		return HAKIOS_IORETURN_NOT_PRIVILEGED;
	}

	lck_rw_lock_shared(g_fp_rwlock);
	uint64_t handle = hakios_fp_lookup_handle_unlocked(
	    &g_fp_reg, fsid0, 0, fileid, file_size,
	    (uint32_t)cd->cputype, (uint32_t)cd->cpusubtype);
	lck_rw_unlock_shared(g_fp_rwlock);

	if (handle == 0ULL) {
		return HAKIOS_IORETURN_NOT_PRIVILEGED;
	}

	ci->page_decrypt = hakios_fp_page_decrypt;
	ci->crypt_end = hakios_fp_crypt_end;
	ci->crypt_ops = (void *)(uintptr_t)handle;
	ci->crypt_refcnt = 0;
	return 0;
}

/* ============================================================================
 * /dev/hakios_fp Root-Only Control-Plane Character Device
 * ============================================================================ */

static bool
hakios_fp_caller_is_root(void)
{
	return kauth_cred_getuid(kauth_cred_get()) == 0;
}

static int
hakios_fp_open(__unused dev_t dev, __unused int flags,
    __unused int devtype, __unused struct proc *p)
{
	if (!g_fp_ready) {
		return ENXIO;
	}
	if (!hakios_fp_caller_is_root()) {
		return EPERM;
	}
	return 0;
}

static int
hakios_fp_close(__unused dev_t dev, __unused int flags,
    __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
hakios_fp_ioctl(__unused dev_t dev, u_long cmd, caddr_t data,
    int fflag, __unused struct proc *p)
{
	if (!g_fp_ready) {
		return ENXIO;
	}
	if (!hakios_fp_caller_is_root()) {
		return EPERM;
	}

	switch (cmd) {
	case HAKIOS_FP_IOC_REGISTER: {
		if ((fflag & FWRITE) == 0) {
			return EPERM;
		}
		struct hakios_fp_reg_req *req = (struct hakios_fp_reg_req *)data;
		int32_t vrc = hakios_fp_validate_reg_req(req);
		if (vrc != HAKIOS_FP_OK) {
			hakios_fp_secure_zero(req->work16, sizeof(req->work16));
			return hakios_fp_err_to_errno(vrc);
		}

		size_t rec_bytes = (size_t)req->records_bytes;
		void *kbuf = kalloc_data((vm_size_t)rec_bytes, Z_WAITOK);
		if (kbuf == NULL) {
			hakios_fp_secure_zero(req->work16, sizeof(req->work16));
			return ENOMEM;
		}

		int cerr = copyin((user_addr_t)req->records_user_addr, kbuf, rec_bytes);
		if (cerr != 0) {
			hakios_fp_secure_zero(kbuf, rec_bytes);
			kfree_data(kbuf, (vm_size_t)rec_bytes);
			hakios_fp_secure_zero(req->work16, sizeof(req->work16));
			return cerr;
		}

		int32_t rc = hakios_fp_registry_register_req(
		    &g_fp_reg, req, (const HakiosFpPageRecord *)kbuf, NULL);

		hakios_fp_secure_zero(kbuf, rec_bytes);
		kfree_data(kbuf, (vm_size_t)rec_bytes);
		hakios_fp_secure_zero(req->work16, sizeof(req->work16));
		return hakios_fp_err_to_errno(rc);
	}

	case HAKIOS_FP_IOC_UNREGISTER: {
		if ((fflag & FWRITE) == 0) {
			return EPERM;
		}
		const struct hakios_fp_unreg_req *req = (const struct hakios_fp_unreg_req *)data;
		int32_t rc = hakios_fp_registry_unregister_req(&g_fp_reg, req, NULL);
		return hakios_fp_err_to_errno(rc);
	}

	case HAKIOS_FP_IOC_FLUSH_ALL:
		if ((fflag & FWRITE) == 0) {
			return EPERM;
		}
		(void)hakios_fp_registry_flush_all(&g_fp_reg);
		return 0;

	case HAKIOS_FP_IOC_GET_STATS:
		hakios_fp_export_uapi_stats(&g_fp_reg, (struct hakios_fp_stats *)data);
		return 0;

	default:
		return ENOTTY;
	}
}

static const struct cdevsw hakios_fp_cdevsw = {
	.d_open     = hakios_fp_open,
	.d_close    = hakios_fp_close,
	.d_read     = eno_rdwrt,
	.d_write    = eno_rdwrt,
	.d_ioctl    = hakios_fp_ioctl,
	.d_stop     = eno_stop,
	.d_reset    = eno_reset,
	.d_ttys     = NULL,
	.d_select   = eno_select,
	.d_mmap     = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type     = 0,
};

static int
sysctl_hakios_fp_stats SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	char buf[256];
	struct hakios_fp_stats st;

	memset(&st, 0, sizeof(st));
	if (g_fp_ready) {
		hakios_fp_export_uapi_stats(&g_fp_reg, &st);
	}
	uint64_t ends = __atomic_load_n(&g_fp_crypt_end_count, __ATOMIC_RELAXED);

	int n = snprintf(buf, sizeof(buf),
	    "enabled=%u hook=%u reg=%u max=%u pages=%llu mem=%llu hit=%llu miss=%llu dec=%llu err=%llu idem=%llu unreg=%llu end=%llu",
	    g_fp_pager_enabled ? 1u : 0u,
	    g_fp_hook_installed ? 1u : 0u,
	    st.reg_count,
	    st.max_entries,
	    (unsigned long long)st.total_pages,
	    (unsigned long long)st.total_rec_bytes,
	    (unsigned long long)st.hit_attach,
	    (unsigned long long)st.miss_attach,
	    (unsigned long long)st.pages_decrypted,
	    (unsigned long long)st.decrypt_errors,
	    (unsigned long long)st.idempotent_hits,
	    (unsigned long long)st.unreg_count,
	    (unsigned long long)ends);
	if (n < 0) {
		return EIO;
	}
	return SYSCTL_OUT(req, buf, (size_t)(n < (int)sizeof(buf) ? n + 1 : (int)sizeof(buf)));
}

SYSCTL_PROC(_hw, OID_AUTO, hakios_fp_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    0, 0, sysctl_hakios_fp_stats, "A", "HakiOS FairPlay apple_protect_pager statistics");

void
hakios_fairplay_init(void)
{
	int32_t enabled = 1, alt = 1;
	int major;

	if (PE_parse_boot_argn("fp_pager", &enabled, sizeof(enabled)) && enabled == 0) {
		g_fp_pager_enabled = 0u;
	} else if (PE_parse_boot_argn("hakios_fp_pager", &alt, sizeof(alt)) && alt == 0) {
		g_fp_pager_enabled = 0u;
	} else {
		g_fp_pager_enabled = 1u;
	}

	g_fp_lck_grp = lck_grp_alloc_init("hakios-fairplay", LCK_GRP_ATTR_NULL);
	g_fp_rwlock = lck_rw_alloc_init(g_fp_lck_grp, LCK_ATTR_NULL);

	HakiosFpMemOps mops = {
		.alloc_fn = hakios_fp_kalloc_cb,
		.free_fn  = hakios_fp_kfree_cb,
		.ctx      = NULL,
	};
	HakiosFpLockOps lops = {
		.lock_fn   = hakios_fp_lock_excl_cb,
		.unlock_fn = hakios_fp_unlock_excl_cb,
		.ctx       = NULL,
	};
	if (hakios_fp_registry_init(&g_fp_reg, &mops, &lops) != HAKIOS_FP_OK) {
		hakios_say("fairplay: registry init failed\n");
		return;
	}

	major = cdevsw_add(-1, &hakios_fp_cdevsw);
	if (major >= 0) {
		devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios_fp");
	}
	g_fp_ready = true;

	if (g_fp_pager_enabled) {
		text_crypter_create_hook_set(hakios_fp_text_crypter_create);
		g_fp_hook_installed = true;
		hakios_say("fairplay: /dev/hakios_fp ready (text_crypter hook active, max_entries=%u, max_mem=%u MiB)\n",
		    HAKIOS_FP_MAX_ENTRIES, (unsigned)(HAKIOS_FP_MAX_TOTAL_REC_MEM >> 20));
	} else {
		hakios_say("fairplay: /dev/hakios_fp ready (text_crypter hook disabled by boot-arg)\n");
	}
}
