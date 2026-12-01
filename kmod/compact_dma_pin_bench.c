// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/cpu.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>

#include "internal.h"

#ifndef CONFIG_X86_64
#error "compact_dma_pin_bench only supports x86_64 calling conventions for kprobes"
#endif

#ifndef CONFIG_CONTIG_ALLOC
#error "compact_dma_pin_bench requires CONFIG_CONTIG_ALLOC"
#endif

#define MOD_NAME "compact_dma_pin_bench"
#define PIN_CHUNK_PAGES 1024UL
#define ALLOC_MAX_COUNT 1048576UL
#define FRAG_MAX_BLOCKS (1UL << 22)

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jialin Wang <wjl.linux@gmail.com>");
MODULE_DESCRIPTION("Direct compaction benchmark for DMA-pinned mapped folios");

static struct proc_dir_entry *proc_root;

static DEFINE_MUTEX(kp_mutex);
static bool kp_registered;
static struct kprobe kp_compact_zone;
static struct kprobe kp_try_to_compact;
static atomic64_t stat_compact_zone_hits = ATOMIC64_INIT(0);
static atomic64_t stat_compact_zone_direct_hits = ATOMIC64_INIT(0);
static atomic64_t stat_try_to_compact_hits = ATOMIC64_INIT(0);

static DEFINE_MUTEX(frag_mutex);
static struct page **anchor_pages;
static unsigned long anchor_base_block;
static unsigned long anchor_nr_blocks;
static unsigned long anchor_count;

static DEFINE_MUTEX(pin_mutex);
static struct page **pinned_pages;
static unsigned long pinned_nr;
static pid_t pinned_pid;
static unsigned long pinned_addr;

static DEFINE_MUTEX(alloc_mutex);
static unsigned long last_attempts;
static unsigned long last_succeeded;
static unsigned long last_failed;
static u64 last_alloc_ns;

static int kp_compact_zone_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct compact_control *cc = (struct compact_control *)regs->di;

	atomic64_inc(&stat_compact_zone_hits);
	if (cc && cc->direct_compaction) {
		/*
		 * Force deterministic full-zone scans across repeated
		 * benchmark attempts instead of stopping on cached hints.
		 */
		cc->whole_zone = true;
		cc->ignore_skip_hint = true;
		atomic64_inc(&stat_compact_zone_direct_hits);
	}
	return 0;
}

static int kp_try_to_compact_pre(struct kprobe *p, struct pt_regs *regs)
{
	int nid;

	atomic64_inc(&stat_try_to_compact_hits);
	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		int z;

		if (!pgdat)
			continue;
		for (z = 0; z < MAX_NR_ZONES; z++) {
			struct zone *zone = &pgdat->node_zones[z];

			if (!populated_zone(zone))
				continue;
			zone->compact_considered = 0;
			zone->compact_defer_shift = 0;
			zone->compact_order_failed = NR_PAGE_ORDERS;
		}
	}
	return 0;
}

static int register_compaction_kprobes(void)
{
	int ret;

	mutex_lock(&kp_mutex);
	if (kp_registered) {
		mutex_unlock(&kp_mutex);
		return 0;
	}

	memset(&kp_compact_zone, 0, sizeof(kp_compact_zone));
	kp_compact_zone.symbol_name = "compact_zone";
	kp_compact_zone.pre_handler = kp_compact_zone_pre;

	memset(&kp_try_to_compact, 0, sizeof(kp_try_to_compact));
	kp_try_to_compact.symbol_name = "try_to_compact_pages";
	kp_try_to_compact.pre_handler = kp_try_to_compact_pre;

	ret = register_kprobe(&kp_compact_zone);
	if (ret) {
		mutex_unlock(&kp_mutex);
		return ret;
	}

	ret = register_kprobe(&kp_try_to_compact);
	if (ret) {
		unregister_kprobe(&kp_compact_zone);
		mutex_unlock(&kp_mutex);
		return ret;
	}

	kp_registered = true;
	mutex_unlock(&kp_mutex);
	return 0;
}

static void unregister_compaction_kprobes(void)
{
	mutex_lock(&kp_mutex);
	if (kp_registered) {
		unregister_kprobe(&kp_try_to_compact);
		unregister_kprobe(&kp_compact_zone);
		kp_registered = false;
	}
	mutex_unlock(&kp_mutex);
}

static int kprobe_proc_show(struct seq_file *m, void *v)
{
	mutex_lock(&kp_mutex);
	seq_printf(m, "registered: %d\n", kp_registered ? 1 : 0);
	seq_printf(m, "compact_zone_hits: %lld\n",
		   atomic64_read(&stat_compact_zone_hits));
	seq_printf(m, "compact_zone_direct_hits: %lld\n",
		   atomic64_read(&stat_compact_zone_direct_hits));
	seq_printf(m, "try_to_compact_hits: %lld\n",
		   atomic64_read(&stat_try_to_compact_hits));
	mutex_unlock(&kp_mutex);
	return 0;
}

static int kprobe_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, kprobe_proc_show, NULL);
}

static ssize_t kprobe_proc_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	char buf[32];
	char *cmd;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	cmd = strim(buf);

	if (!strcmp(cmd, "1")) {
		ret = register_compaction_kprobes();
	} else if (!strcmp(cmd, "0")) {
		unregister_compaction_kprobes();
	} else if (!strcmp(cmd, "reset")) {
		atomic64_set(&stat_compact_zone_hits, 0);
		atomic64_set(&stat_compact_zone_direct_hits, 0);
		atomic64_set(&stat_try_to_compact_hits, 0);
	} else {
		return -EINVAL;
	}

	return ret ? ret : count;
}

static const struct proc_ops kprobe_proc_ops = {
	.proc_open	= kprobe_proc_open,
	.proc_read	= seq_read,
	.proc_write	= kprobe_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int ensure_anchor_array_locked(void)
{
	unsigned long min_pfn = ULONG_MAX, max_pfn = 0;
	unsigned long base_blk, end_blk, nr_blks;
	int nid;

	if (anchor_pages)
		return 0;

	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		int z;

		if (!pgdat)
			continue;
		for (z = 0; z < MAX_NR_ZONES; z++) {
			struct zone *zone = &pgdat->node_zones[z];

			if (!populated_zone(zone))
				continue;
			min_pfn = min(min_pfn, zone->zone_start_pfn);
			max_pfn = max(max_pfn, zone_end_pfn(zone));
		}
	}

	if (min_pfn >= max_pfn)
		return -ENODEV;

	base_blk = min_pfn >> pageblock_order;
	end_blk = (max_pfn + pageblock_nr_pages - 1) >> pageblock_order;
	nr_blks = end_blk - base_blk;
	if (!nr_blks || nr_blks > FRAG_MAX_BLOCKS)
		return -EINVAL;

	anchor_pages = vzalloc(nr_blks * sizeof(struct page *));
	if (!anchor_pages)
		return -ENOMEM;

	anchor_base_block = base_blk;
	anchor_nr_blocks = nr_blks;
	anchor_count = 0;
	return 0;
}

static void clear_anchors_locked(void)
{
	unsigned long i;

	if (!anchor_pages)
		return;

	for (i = 0; i < anchor_nr_blocks; i++) {
		if (anchor_pages[i]) {
			__free_page(anchor_pages[i]);
			anchor_pages[i] = NULL;
		}
	}
	vfree(anchor_pages);
	anchor_pages = NULL;
	anchor_base_block = 0;
	anchor_nr_blocks = 0;
	anchor_count = 0;
}

static bool block_is_anchored_locked(unsigned long pfn, struct zone *zone)
{
	unsigned long pfn_blk = pfn >> pageblock_order;
	struct page *ap;

	if (!anchor_pages || pfn_blk < anchor_base_block ||
	    pfn_blk - anchor_base_block >= anchor_nr_blocks)
		return false;

	ap = anchor_pages[pfn_blk - anchor_base_block];
	return ap && page_zone(ap) == zone;
}

static bool scan_pageblock_unmovable(struct zone *zone, unsigned long pfn,
				     unsigned long end_pfn, bool *has_valid,
				     unsigned long *last_valid_pfn)
{
	unsigned long cur = max(pfn, zone->zone_start_pfn);
	unsigned long b_end = min(pfn + pageblock_nr_pages, end_pfn);
	bool valid = false;
	unsigned long last_pfn = 0;

	for (; cur < b_end; cur++) {
		struct page *p = pfn_to_online_page(cur);

		if (!p || page_zone(p) != zone)
			continue;
		valid = true;
		last_pfn = cur;
		if (PageBuddy(p)) {
			unsigned int ord = READ_ONCE(page_private(p));

			if (ord <= MAX_PAGE_ORDER) {
				unsigned long skip = (1UL << ord) - 1;

				cur = min(cur + skip, b_end - 1);
				last_pfn = cur;
			}
			continue;
		}
		if (!PageLRU(p)) {
			if (is_free_buddy_page(p)) {
				if (cur == pfn) {
					last_pfn = b_end - 1;
					break;
				}
				continue;
			}
			*has_valid = true;
			if (last_valid_pfn)
				*last_valid_pfn = last_pfn;
			return true;
		}
	}

	*has_valid = valid;
	if (last_valid_pfn)
		*last_valid_pfn = last_pfn;
	return false;
}

struct order9_ctx {
	gfp_t gfp;
	struct list_head skip_list;
	struct task_struct *caller;
};

static long drain_order9_cpu_fn(void *arg)
{
	struct order9_ctx *ctx = arg;
	unsigned long iter = 0;

	for (;;) {
		struct page *page;
		unsigned long pfn_blk;

		if (signal_pending(ctx->caller))
			return -EINTR;
		page = alloc_pages(ctx->gfp, pageblock_order);
		if (!page)
			break;

		pfn_blk = page_to_pfn(page) >> pageblock_order;
		if (pfn_blk >= anchor_base_block &&
		    pfn_blk - anchor_base_block < anchor_nr_blocks &&
		    !anchor_pages[pfn_blk - anchor_base_block]) {
			/*
			 * Anchor the last page so MIGRATE_ASYNC scans pinned
			 * pages earlier in the block before aborting on it.
			 */
			split_page(page, pageblock_order);
			anchor_pages[pfn_blk - anchor_base_block] =
				page + pageblock_nr_pages - 1;
			anchor_count++;
			free_contig_range(page_to_pfn(page),
					  pageblock_nr_pages - 1);
		} else {
			list_add_tail(&page->lru, &ctx->skip_list);
		}

		if ((++iter & 0x3f) == 0)
			cond_resched();
	}
	return 0;
}

static int drain_order9_gfp_all_cpus_locked(gfp_t gfp)
{
	struct order9_ctx ctx = {
		.gfp = gfp,
		.caller = current,
	};
	struct page *page, *tmp;
	int cpu, ret = 0;

	INIT_LIST_HEAD(&ctx.skip_list);

	/*
	 * THP-sized order-9 pages can sit in per-CPU lists, so drain across
	 * all online CPUs rather than relying on an indirect PCP flush hack.
	 */
	for_each_online_cpu(cpu) {
		ret = work_on_cpu(cpu, drain_order9_cpu_fn, &ctx);
		if (ret)
			break;
	}

	list_for_each_entry_safe(page, tmp, &ctx.skip_list, lru) {
		list_del_init(&page->lru);
		__free_pages(page, pageblock_order);
	}
	return ret;
}

static int drain_order9_all_cpus_locked(void)
{
	/*
	 * Keep pageblocks MIGRATE_MOVABLE and avoid waking kswapd/kcompactd.
	 */
	gfp_t mov_gfp = (GFP_HIGHUSER_MOVABLE & ~__GFP_RECLAIM) | __GFP_NOWARN;
	gfp_t unmov_gfp = (GFP_KERNEL & ~__GFP_RECLAIM) | __GFP_NOWARN;
	int ret;

	ret = drain_order9_gfp_all_cpus_locked(mov_gfp);
	if (ret)
		return ret;

	/*
	 * Order-9 PCP maintains separate movable and non-movable lists; drain
	 * the non-movable list after all movable order-9 blocks are anchored.
	 */
	return drain_order9_gfp_all_cpus_locked(unmov_gfp);
}

static int anchor_compactible_blocks_locked(void)
{
	int nid;

	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		int z;

		if (!pgdat)
			continue;
		for (z = 0; z < MAX_NR_ZONES; z++) {
			struct zone *zone = &pgdat->node_zones[z];
			unsigned long pfn, end_pfn;

			if (!populated_zone(zone))
				continue;

			pfn = pageblock_start_pfn(zone->zone_start_pfn);
			end_pfn = zone_end_pfn(zone);
			for (; pfn < end_pfn; pfn += pageblock_nr_pages) {
				unsigned long pfn_blk = pfn >> pageblock_order;
				unsigned long target_pfn = 0;
				bool has_valid = false;
				int ret;

				if (signal_pending(current))
					return -EINTR;
				if (block_is_anchored_locked(pfn, zone))
					continue;
				if (pfn_blk < anchor_base_block ||
				    pfn_blk - anchor_base_block >= anchor_nr_blocks)
					continue;
				if (scan_pageblock_unmovable(zone, pfn, end_pfn,
							     &has_valid,
							     &target_pfn))
					continue;
				if (!has_valid || !pfn_to_online_page(target_pfn))
					continue;

				/*
				 * Reserve a single anchor page at the end of
				 * each remaining compactible block directly
				 * instead of exhausting buddy with temp lists.
				 */
				ret = alloc_contig_range(target_pfn,
							 target_pfn + 1,
							 ACR_FLAGS_NONE,
							 GFP_KERNEL | __GFP_NOWARN);
				if (ret == -EBUSY)
					ret = alloc_contig_range(target_pfn,
								 target_pfn + 1,
								 ACR_FLAGS_CMA,
								 GFP_KERNEL | __GFP_NOWARN);
				if (!ret) {
					anchor_pages[pfn_blk - anchor_base_block] =
						pfn_to_page(target_pfn);
					anchor_count++;
				}
				cond_resched();
			}
		}
	}
	return 0;
}

static int fragment_anchors_locked(void)
{
	int ret;

	ret = ensure_anchor_array_locked();
	if (ret)
		return ret;

	cpus_read_lock();
	ret = drain_order9_all_cpus_locked();
	cpus_read_unlock();
	if (ret)
		return ret;

	ret = anchor_compactible_blocks_locked();
	if (ret)
		return ret;

	cpus_read_lock();
	ret = drain_order9_all_cpus_locked();
	cpus_read_unlock();
	return ret;
}

static int fragment_proc_show(struct seq_file *m, void *v)
{
	unsigned long total_blocks = 0;
	unsigned long unmovable_blocks = 0;
	int nid;

	mutex_lock(&frag_mutex);
	for_each_online_node(nid) {
		pg_data_t *pgdat = NODE_DATA(nid);
		int z;

		if (!pgdat)
			continue;
		for (z = 0; z < MAX_NR_ZONES; z++) {
			struct zone *zone = &pgdat->node_zones[z];
			unsigned long pfn, end_pfn;

			if (!populated_zone(zone))
				continue;

			pfn = pageblock_start_pfn(zone->zone_start_pfn);
			end_pfn = zone_end_pfn(zone);
			for (; pfn < end_pfn; pfn += pageblock_nr_pages) {
				bool has_valid = false;
				bool has_unmovable;

				if (block_is_anchored_locked(pfn, zone)) {
					total_blocks++;
					unmovable_blocks++;
					continue;
				}
				has_unmovable = scan_pageblock_unmovable(
					zone, pfn, end_pfn, &has_valid, NULL);
				if (has_valid) {
					total_blocks++;
					if (has_unmovable)
						unmovable_blocks++;
				}
			}
		}
	}

	seq_printf(m, "anchored_blocks: %lu\n", anchor_count);
	seq_printf(m, "anchored_bytes: %lu\n", anchor_count * PAGE_SIZE);
	seq_printf(m, "total_blocks: %lu\n", total_blocks);
	seq_printf(m, "unmovable_blocks: %lu\n", unmovable_blocks);
	seq_printf(m, "compactible_blocks: %lu\n",
		   total_blocks - unmovable_blocks);
	mutex_unlock(&frag_mutex);
	return 0;
}

static int fragment_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, fragment_proc_show, NULL);
}

static ssize_t fragment_proc_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	char buf[32];
	char *cmd;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	cmd = strim(buf);

	mutex_lock(&frag_mutex);
	if (!strcmp(cmd, "1"))
		ret = fragment_anchors_locked();
	else if (!strcmp(cmd, "0"))
		clear_anchors_locked();
	else
		ret = -EINVAL;
	mutex_unlock(&frag_mutex);

	return ret ? ret : count;
}

static const struct proc_ops fragment_proc_ops = {
	.proc_open	= fragment_proc_open,
	.proc_read	= seq_read,
	.proc_write	= fragment_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static void unpin_locked(void)
{
	if (pinned_pages) {
		if (pinned_nr)
			unpin_user_pages(pinned_pages, pinned_nr);
		vfree(pinned_pages);
		pinned_pages = NULL;
	}
	pinned_nr = 0;
	pinned_pid = 0;
	pinned_addr = 0;
}

static int do_pin_locked(unsigned long addr, unsigned long len)
{
	struct page **pages;
	unsigned long nr_pages, done = 0;

	if (!len || (addr & ~PAGE_MASK) || (len & ~PAGE_MASK))
		return -EINVAL;

	unpin_locked();

	nr_pages = len >> PAGE_SHIFT;
	pages = vmalloc(nr_pages * sizeof(struct page *));
	if (!pages)
		return -ENOMEM;

	while (done < nr_pages) {
		unsigned long chunk = min(nr_pages - done, PIN_CHUNK_PAGES);
		unsigned long cur_addr = addr + (done << PAGE_SHIFT);
		long ret;

		if (signal_pending(current)) {
			if (done)
				unpin_user_pages(pages, done);
			vfree(pages);
			return -EINTR;
		}

		ret = pin_user_pages_fast(cur_addr, chunk,
					  FOLL_WRITE | FOLL_LONGTERM,
					  pages + done);
		if (ret <= 0) {
			if (done)
				unpin_user_pages(pages, done);
			vfree(pages);
			return ret < 0 ? (int)ret : -EFAULT;
		}
		done += ret;
		cond_resched();
	}

	pinned_pages = pages;
	pinned_nr = nr_pages;
	pinned_pid = task_pid_nr(current);
	pinned_addr = addr;
	return 0;
}

static int pin_proc_show(struct seq_file *m, void *v)
{
	mutex_lock(&pin_mutex);
	seq_printf(m, "pinned_pages: %lu\n", pinned_nr);
	seq_printf(m, "pinned_bytes: %lu\n", pinned_nr * PAGE_SIZE);
	seq_printf(m, "pinned_pid: %d\n", pinned_pid);
	seq_printf(m, "pinned_addr: 0x%lx\n", pinned_addr);
	mutex_unlock(&pin_mutex);
	return 0;
}

static int pin_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, pin_proc_show, NULL);
}

static ssize_t pin_proc_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	char buf[128];
	char *cmd;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	cmd = strim(buf);

	mutex_lock(&pin_mutex);
	if (!strcmp(cmd, "unpin") || !strcmp(cmd, "0")) {
		unpin_locked();
	} else if (!strncmp(cmd, "pin ", 4)) {
		unsigned long addr, len;

		if (sscanf(cmd + 4, "%lx %lu", &addr, &len) != 2)
			ret = -EINVAL;
		else
			ret = do_pin_locked(addr, len);
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&pin_mutex);

	return ret ? ret : count;
}

static const struct proc_ops pin_proc_ops = {
	.proc_open	= pin_proc_open,
	.proc_read	= seq_read,
	.proc_write	= pin_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int alloc_2m_proc_show(struct seq_file *m, void *v)
{
	mutex_lock(&alloc_mutex);
	seq_printf(m, "attempts: %lu\n", last_attempts);
	seq_printf(m, "succeeded: %lu\n", last_succeeded);
	seq_printf(m, "failed: %lu\n", last_failed);
	seq_printf(m, "alloc_ns: %llu\n", last_alloc_ns);
	seq_printf(m, "alloc_ms: %llu.%03llu\n",
		   last_alloc_ns / 1000000ULL,
		   (last_alloc_ns % 1000000ULL) / 1000ULL);
	mutex_unlock(&alloc_mutex);
	return 0;
}

static int alloc_2m_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, alloc_2m_proc_show, NULL);
}

static ssize_t alloc_2m_proc_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	char buf[32];
	unsigned long nr_req, i, nr_ok = 0, nr_fail = 0;
	struct page **pages;
	u64 t0, t1;
	int ret = 0;

	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	ret = kstrtoul(strim(buf), 10, &nr_req);
	if (ret || nr_req == 0 || nr_req > ALLOC_MAX_COUNT)
		return -EINVAL;

	pages = vzalloc(nr_req * sizeof(struct page *));
	if (!pages)
		return -ENOMEM;

	mutex_lock(&alloc_mutex);
	t0 = ktime_get_ns();
	for (i = 0; i < nr_req; i++) {
		struct page *p;

		if (signal_pending(current)) {
			ret = -EINTR;
			break;
		}
		p = alloc_pages(GFP_TRANSHUGE, pageblock_order);
		if (p)
			pages[nr_ok++] = p;
		else
			nr_fail++;
		cond_resched();
	}
	t1 = ktime_get_ns();

	for (i = 0; i < nr_ok; i++)
		__free_pages(pages[i], pageblock_order);

	last_attempts = nr_ok + nr_fail;
	last_succeeded = nr_ok;
	last_failed = nr_fail;
	last_alloc_ns = t1 - t0;
	mutex_unlock(&alloc_mutex);

	vfree(pages);
	return ret ? ret : count;
}

static const struct proc_ops alloc_2m_proc_ops = {
	.proc_open	= alloc_2m_proc_open,
	.proc_read	= seq_read,
	.proc_write	= alloc_2m_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init compact_dma_pin_bench_init(void)
{
	if (pageblock_order != get_order(SZ_2M)) {
		pr_err(MOD_NAME ": unexpected pageblock_order %u\n",
		       pageblock_order);
		return -EINVAL;
	}

	proc_root = proc_mkdir(MOD_NAME, NULL);
	if (!proc_root)
		return -ENOMEM;

	if (!proc_create("kprobe", 0644, proc_root, &kprobe_proc_ops) ||
	    !proc_create("fragment", 0644, proc_root, &fragment_proc_ops) ||
	    !proc_create("pin", 0644, proc_root, &pin_proc_ops) ||
	    !proc_create("alloc_2m", 0644, proc_root, &alloc_2m_proc_ops)) {
		remove_proc_subtree(MOD_NAME, NULL);
		return -ENOMEM;
	}

	return 0;
}

static void __exit compact_dma_pin_bench_exit(void)
{
	unregister_compaction_kprobes();

	mutex_lock(&pin_mutex);
	unpin_locked();
	mutex_unlock(&pin_mutex);

	mutex_lock(&frag_mutex);
	clear_anchors_locked();
	mutex_unlock(&frag_mutex);

	remove_proc_subtree(MOD_NAME, NULL);
}

module_init(compact_dma_pin_bench_init);
module_exit(compact_dma_pin_bench_exit);
