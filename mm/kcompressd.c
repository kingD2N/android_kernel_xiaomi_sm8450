// SPDX-License-Identifier: GPL-2.0
/*
 * Kcompressd: move zram compression out of kswapd.
 *
 * When kswapd writes an anon page to a synchronous swap device (zram),
 * the compression runs inline and holds up page scanning. Kcompressd
 * takes those writes from a per-node FIFO and does them in its own thread.
 *
 * Based on "mm: Add Kcompressd for accelerated memory compression" by
 * Qun-Wei Lin and Barry Song, and on the KMI-safe layout of the Melt 5.10
 * port: all state lives here, outside struct pglist_data.
 */
#define pr_fmt(fmt) "kcompressd: " fmt

#include <linux/init.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/nodemask.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/wait.h>
#include <linux/writeback.h>

#include "internal.h"

#define KCOMPRESS_FIFO_SIZE	256

struct kcompress {
	wait_queue_head_t wait;
	spinlock_t lock;	/* kswapd_per_node= can start several producers */
	struct task_struct *task;
	DECLARE_KFIFO_PTR(fifo, struct page *);
};

static struct kcompress kcompress_data[MAX_NUMNODES];

/*
 * Called from swap_writepage() with the page locked and in the swap cache.
 * The swap cache keeps the page alive and the lock keeps it there until
 * kcompressd has started the write, so no extra reference is needed.
 */
bool kcompressd_store(struct page *page)
{
	struct kcompress *kc = &kcompress_data[numa_node_id()];
	bool queued;

	if (unlikely(!smp_load_acquire(&kc->task)))
		return false;
	if (!current_is_kswapd() || current == kc->task)
		return false;
	if (!PageAnon(page))
		return false;
	if (!(data_race(page_swap_info(page)->flags) & SWP_SYNCHRONOUS_IO))
		return false;

	if (!spin_trylock(&kc->lock))
		return false;
	queued = kfifo_put(&kc->fifo, page);
	spin_unlock(&kc->lock);
	if (!queued)
		return false;

	wake_up_interruptible(&kc->wait);
	return true;
}

static int kcompressd(void *p)
{
	struct kcompress *kc = p;
	struct page *page;
	struct writeback_control wbc = {
		.sync_mode = WB_SYNC_NONE,
		.nr_to_write = SWAP_CLUSTER_MAX,
		.range_start = 0,
		.range_end = LLONG_MAX,
		.for_reclaim = 1,
	};

	/* Behave like kswapd: may dip into reserves, never direct-reclaims. */
	current->flags |= PF_MEMALLOC | PF_KSWAPD;

	while (!kthread_should_stop()) {
		wait_event_interruptible(kc->wait,
					 !kfifo_is_empty(&kc->fifo) ||
					 kthread_should_stop());

		while (kfifo_get(&kc->fifo, &page))
			__swap_writepage(page, &wbc, end_swap_bio_write);
	}

	current->flags &= ~(PF_MEMALLOC | PF_KSWAPD);
	return 0;
}

static int __init kcompressd_init(void)
{
	struct task_struct *tsk;
	int nid;

	for_each_node_state(nid, N_MEMORY) {
		struct kcompress *kc = &kcompress_data[nid];

		init_waitqueue_head(&kc->wait);
		spin_lock_init(&kc->lock);
		if (kfifo_alloc(&kc->fifo, KCOMPRESS_FIFO_SIZE, GFP_KERNEL)) {
			pr_err("node %d: kfifo_alloc failed\n", nid);
			continue;
		}

		tsk = kthread_create_on_node(kcompressd, kc, nid,
					     "kcompressd%d", nid);
		if (IS_ERR(tsk)) {
			pr_err("node %d: failed to start: %ld\n", nid, PTR_ERR(tsk));
			kfifo_free(&kc->fifo);
			continue;
		}

		/* Publish the thread only once its FIFO is ready. */
		smp_store_release(&kc->task, tsk);
		wake_up_process(tsk);
	}

	return 0;
}
module_init(kcompressd_init);
