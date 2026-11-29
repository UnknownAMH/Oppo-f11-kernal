// SPDX-License-Identifier: GPL-2.0
/*
 * Baseband Guard - deny destructive operations on protected block devices.
 *
 * This is a self-contained LSM: it uses only public LSM hooks and the public
 * SELinux query API (security_task_getsecid()/security_secctx_to_secid()).
 * It does not include or modify any SELinux private structure.
 *
 * Trust model:
 *   - A process currently running in one of the root-manager domains
 *     (u:r:su:s0, u:r:ksu:s0, u:r:magisk:s0) is untrusted.
 *   - A process that was spawned from such a domain stays untrusted across
 *     later execs/domain transitions (tracked per struct cred).
 *   - Everything else is trusted; the guard is a no-op when SELinux is
 *     absent or its policy has none of those domains.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/security.h>
#include <linux/lsm_hooks.h>
#include <linux/fs.h>
#include <linux/binfmts.h>
#include <linux/mm.h>
#include <linux/blk_types.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/version.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/hashtable.h>
#include <linux/spinlock.h>

#include "kernel_compat.h"
#include "baseband_guard.h"
#include "blkdev_helper.h"

/* ------------------------------------------------------------------------- */
/* Device allowlist                                                          */
/* ------------------------------------------------------------------------- */

struct device_hash_node {
	dev_t dev;
	struct hlist_node h;
};
DEFINE_HASHTABLE(allowed_devs, 7);

static bool allow_has(dev_t dev)
{
	struct device_hash_node *p;

	hash_for_each_possible(allowed_devs, p, h, (u64)dev)
		if (p->dev == dev)
			return true;
	return false;
}

static void allow_add(dev_t dev)
{
	struct device_hash_node *n;

	if (!dev || allow_has(dev))
		return;
	n = kmalloc(sizeof(*n), GFP_ATOMIC);
	if (!n)
		return;
	n->dev = dev;
	hash_add(allowed_devs, &n->h, (u64)dev);
	bb_pr("allow-cache dev %u:%u\n", MAJOR(dev), MINOR(dev));
}

static bool is_zram_device(dev_t dev)
{
	bool is_zram = bbg_is_named_device(dev, "zram");

	if (is_zram)
		bb_pr("zram dev %u:%u identified, whitelisting\n",
		      MAJOR(dev), MINOR(dev));
	return is_zram;
}

static bool reverse_allow_match_and_cache(dev_t cur)
{
	if (!cur)
		return false;
	if (is_zram_device(cur)) {
		allow_add(cur);
		return true;
	}
	if (is_allowed_partition_dev_resolve(cur)) {
		allow_add(cur);
		return true;
	}
	return false;
}

/* ------------------------------------------------------------------------- */
/* Untrusted-cred tracking (replaces the old SELinux cred-blob patch)        */
/* ------------------------------------------------------------------------- */

struct bbg_cred_entry {
	const struct cred *cred;
	struct hlist_node node;
};

static DEFINE_HASHTABLE(bbg_untrusted_creds, 6);
static DEFINE_SPINLOCK(bbg_untrusted_lock);

static bool bbg_cred_is_untrusted(const struct cred *cred)
{
	struct bbg_cred_entry *entry;
	bool found = false;
	unsigned long flags;

	spin_lock_irqsave(&bbg_untrusted_lock, flags);
	hash_for_each_possible(bbg_untrusted_creds, entry, node,
			       (unsigned long)cred) {
		if (entry->cred == cred) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&bbg_untrusted_lock, flags);

	return found;
}

static void bbg_cred_mark_untrusted(const struct cred *cred, gfp_t gfp)
{
	struct bbg_cred_entry *entry;
	unsigned long flags;
	bool found = false;

	if (!cred)
		return;

	entry = kmalloc(sizeof(*entry), gfp);
	if (!entry)
		return;
	entry->cred = cred;

	spin_lock_irqsave(&bbg_untrusted_lock, flags);
	{
		struct bbg_cred_entry *cur;

		hash_for_each_possible(bbg_untrusted_creds, cur, node,
				       (unsigned long)cred) {
			if (cur->cred == cred) {
				found = true;
				break;
			}
		}
		if (!found) {
			hash_add(bbg_untrusted_creds, &entry->node,
				 (unsigned long)cred);
			entry = NULL;	/* ownership transferred to the table */
		}
	}
	spin_unlock_irqrestore(&bbg_untrusted_lock, flags);

	kfree(entry);
}

static void bbg_cred_clear_untrusted(const struct cred *cred)
{
	struct bbg_cred_entry *entry;
	struct hlist_node *tmp;
	unsigned long flags;

	spin_lock_irqsave(&bbg_untrusted_lock, flags);
	hash_for_each_possible_safe(bbg_untrusted_creds, entry, tmp, node,
				    (unsigned long)cred) {
		if (entry->cred == cred) {
			hash_del(&entry->node);
			kfree(entry);
		}
	}
	spin_unlock_irqrestore(&bbg_untrusted_lock, flags);
}

/* ------------------------------------------------------------------------- */
/* SELinux domain check (public API only)                                    */
/* ------------------------------------------------------------------------- */

#define BBG_SID_UNKNOWN		((u32)-1)

static u32 bbg_su_sid = BBG_SID_UNKNOWN;
static u32 bbg_ksu_sid = BBG_SID_UNKNOWN;
static u32 bbg_magisk_sid = BBG_SID_UNKNOWN;

static u32 bbg_lookup_secid(const char *ctx)
{
	u32 sid;

	if (security_secctx_to_secid(ctx, strlen(ctx), &sid))
		return BBG_SID_UNKNOWN;
	return sid;
}

/*
 * Called from bprm_set_creds only (sleepable context). The policy may not be
 * loaded yet during early boot, so keep retrying until each domain resolves.
 */
static void bbg_resolve_domains(void)
{
	if (READ_ONCE(bbg_su_sid) == BBG_SID_UNKNOWN)
		WRITE_ONCE(bbg_su_sid, bbg_lookup_secid("u:r:su:s0"));
	if (READ_ONCE(bbg_ksu_sid) == BBG_SID_UNKNOWN)
		WRITE_ONCE(bbg_ksu_sid, bbg_lookup_secid("u:r:ksu:s0"));
	if (READ_ONCE(bbg_magisk_sid) == BBG_SID_UNKNOWN)
		WRITE_ONCE(bbg_magisk_sid, bbg_lookup_secid("u:r:magisk:s0"));
}

static bool bbg_sid_untrusted(u32 sid)
{
	u32 v;

	v = READ_ONCE(bbg_su_sid);
	if (v != BBG_SID_UNKNOWN && sid == v)
		return true;
	v = READ_ONCE(bbg_ksu_sid);
	if (v != BBG_SID_UNKNOWN && sid == v)
		return true;
	v = READ_ONCE(bbg_magisk_sid);
	if (v != BBG_SID_UNKNOWN && sid == v)
		return true;
	return false;
}

static u32 bbg_current_sid(void)
{
	u32 sid = 0;

	security_task_getsecid(current, &sid);
	return sid;
}

static bool bbg_current_untrusted(void)
{
	if (bbg_sid_untrusted(bbg_current_sid()))
		return true;
	return bbg_cred_is_untrusted(current_cred());
}

/* ------------------------------------------------------------------------- */
/* Logging / deny                                                            */
/* ------------------------------------------------------------------------- */

static const char *bbg_file_path(struct file *file, char *buf, int buflen)
{
	char *p;

	if (!file || !buf || buflen <= 0)
		return NULL;
	buf[0] = '\0';
	p = d_path(&file->f_path, buf, buflen);
	return IS_ERR(p) ? NULL : p;
}

static int bbg_get_cmdline(char *buf, int buflen)
{
	int n, i;

	if (!buf || buflen <= 0)
		return 0;
	n = get_cmdline(current, buf, buflen);
	if (n <= 0)
		return 0;
	for (i = 0; i < n - 1; i++)
		if (buf[i] == '\0')
			buf[i] = ' ';
	if (n < buflen)
		buf[n] = '\0';
	else
		buf[buflen - 1] = '\0';
	return n;
}

static void bbg_log_deny_detail(const char *why, struct file *file,
				struct inode *inode, unsigned int cmd_opt)
{
	const int PATH_BUFLEN = 256;
	const int CMD_BUFLEN = 256;
	char *pathbuf = kmalloc(PATH_BUFLEN, GFP_ATOMIC);
	char *cmdbuf = kmalloc(CMD_BUFLEN, GFP_ATOMIC);
	const char *path = pathbuf ? bbg_file_path(file, pathbuf, PATH_BUFLEN) : NULL;
	dev_t dev = inode ? inode->i_rdev : 0;

	if (cmdbuf)
		bbg_get_cmdline(cmdbuf, CMD_BUFLEN);

	if (cmd_opt) {
		pr_info("baseband_guard: deny %s cmd=0x%x dev=%u:%u path=%s pid=%d comm=%s argv=\"%s\"\n",
			why, cmd_opt, MAJOR(dev), MINOR(dev),
			path ? path : "?", current->pid, current->comm,
			cmdbuf ? cmdbuf : "?");
	} else {
		pr_info("baseband_guard: deny %s dev=%u:%u path=%s pid=%d comm=%s argv=\"%s\"\n",
			why, MAJOR(dev), MINOR(dev),
			path ? path : "?", current->pid, current->comm,
			cmdbuf ? cmdbuf : "?");
	}

	kfree(cmdbuf);
	kfree(pathbuf);
}

static int deny(const char *why, struct file *file, struct inode *inode,
		unsigned int cmd_opt)
{
	bbg_log_deny_detail(why, file, inode, cmd_opt);
	bb_pr_rl("deny %s pid=%d comm=%s\n", why, current->pid, current->comm);
	if (!BB_ENFORCING)
		return 0;
	return -EPERM;
}

/* ------------------------------------------------------------------------- */
/* LSM hooks                                                                 */
/* ------------------------------------------------------------------------- */

static int bb_file_permission(struct file *file, int mask)
{
	struct inode *inode;

	/* Cheap gates first: this hook runs on every file permission check. */
	if (!(mask & MAY_WRITE))
		return 0;
	if (!file)
		return 0;
	inode = file_inode(file);
	if (!inode || likely(!S_ISBLK(inode->i_mode)))
		return 0;

	if (!bbg_current_untrusted())
		return 0;

	if (allow_has(inode->i_rdev) ||
	    reverse_allow_match_and_cache(inode->i_rdev))
		return 0;

	return deny("write to protected partition", file, inode, 0);
}

static int bb_inode_setattr(struct dentry *dentry, struct iattr *iattr)
{
	struct inode *inode = d_inode(dentry);

	if (!inode || likely(!S_ISBLK(inode->i_mode)))
		return 0;

	if (!bbg_current_untrusted())
		return 0;

	if (allow_has(inode->i_rdev) ||
	    reverse_allow_match_and_cache(inode->i_rdev))
		return 0;

	return deny("setattr on protected partition", NULL, inode, 0);
}

static bool is_destructive_ioctl(unsigned int cmd)
{
	switch (cmd) {
	case BLKDISCARD:
	case BLKSECDISCARD:
	case BLKZEROOUT:
#ifdef BLKPG
	case BLKPG:
#endif
#ifdef BLKTRIM
	case BLKTRIM:
#endif
#ifdef BLKRRPART
	case BLKRRPART:
#endif
#ifdef BLKSETRO
	case BLKSETRO:
#endif
#ifdef BLKSETBADSECTORS
	case BLKSETBADSECTORS:
#endif
		return true;
	default:
		return false;
	}
}

static int bb_file_ioctl(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	struct inode *inode;

	if (!file)
		return 0;
	inode = file_inode(file);
	if (!inode || likely(!S_ISBLK(inode->i_mode)))
		return 0;
	if (!is_destructive_ioctl(cmd))
		return 0;

	if (!bbg_current_untrusted())
		return 0;

	if (allow_has(inode->i_rdev) ||
	    reverse_allow_match_and_cache(inode->i_rdev))
		return 0;

	return deny("destructive ioctl on protected partition", file, inode, cmd);
}

static int bb_bprm_set_creds(struct linux_binprm *bprm)
{
	u32 sid;

	bbg_resolve_domains();

	sid = bbg_current_sid();
	if (bbg_sid_untrusted(sid)) {
		bbg_cred_mark_untrusted(bprm->cred, GFP_ATOMIC);
		pr_info("baseband_guard: pid %d marked untrusted (selinux sid %u)\n",
			current->pid, sid);
	}
	return 0;
}

static int bb_cred_prepare(struct cred *new, const struct cred *old,
			   gfp_t gfp)
{
	if (bbg_cred_is_untrusted(old))
		bbg_cred_mark_untrusted(new, gfp);
	return 0;
}

static void bb_cred_transfer(struct cred *new, const struct cred *old)
{
	if (bbg_cred_is_untrusted(old))
		bbg_cred_mark_untrusted(new, GFP_ATOMIC);
}

static void bb_cred_free(struct cred *cred)
{
	bbg_cred_clear_untrusted(cred);
}

static struct security_hook_list bb_hooks[] = {
	LSM_HOOK_INIT(file_permission, bb_file_permission),
	LSM_HOOK_INIT(file_ioctl, bb_file_ioctl),
	LSM_HOOK_INIT(inode_setattr, bb_inode_setattr),
	LSM_HOOK_INIT(bprm_set_creds, bb_bprm_set_creds),
	LSM_HOOK_INIT(cred_prepare, bb_cred_prepare),
	LSM_HOOK_INIT(cred_transfer, bb_cred_transfer),
	LSM_HOOK_INIT(cred_free, bb_cred_free),
};

static int __init bbg_init(void)
{
	security_add_hooks(bb_hooks, ARRAY_SIZE(bb_hooks), "baseband_guard");
	pr_info("baseband_guard: version %s (%s)\n", BBG_VERSION, BBG_REPO);
	return 0;
}

/* Must run after SELinux has registered its hooks. */
late_initcall(bbg_init);

MODULE_DESCRIPTION("Protect important block partitions from destructive writes");
MODULE_AUTHOR("秋刀鱼 & https://t.me/qdykernel");
MODULE_LICENSE("GPL v2");
