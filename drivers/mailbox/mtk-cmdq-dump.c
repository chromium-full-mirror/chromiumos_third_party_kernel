// SPDX-License-Identifier: GPL-2.0
//
// Copyright (c) 2026 MediaTek Inc.
//
// GCE thread dump of the MediaTek CMDQ mailbox.
//
// When a thread raises an instruction error IRQ or does not stop in time
// for mbox_flush(), its registers and the instructions around its PC are
// copied under the channel lock and printed from a worker. Instructions
// are printed as raw 64-bit values. The GCE is never powered up for a dump.
//
// With CONFIG_DEBUG_FS, cmdq/<gce>/{summary,dump} dump the threads on
// demand, with whole packets instead of a window around PC.

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox_controller.h>
#include <linux/mailbox/mtk-cmdq-mailbox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/ratelimit.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "mtk-cmdq-dump.h"

/* GCE thread registers, as in mtk-cmdq-mailbox.c */
#define CMDQ_THR_ENABLE_TASK		0x04
#define CMDQ_THR_CURR_STATUS		0x0c
#define CMDQ_THR_CURR_ADDR		0x20
#define CMDQ_THR_END_ADDR		0x24
#define CMDQ_THR_WAIT_TOKEN		0x30
#define CMDQ_THR_ENABLED		0x1

#define CMDQ_DUMP_MAX_TASKS		8
#define CMDQ_DUMP_AUTO_INSTS		33	/* window around PC in dmesg */
#define CMDQ_DUMP_DEBUGFS_INSTS		1024	/* per thread in debugfs */
#define CMDQ_DUMP_NAME_LEN		32
#define CMDQ_DUMP_LINE_LEN		256
#define CMDQ_DUMP_RATELIMIT_INTERVAL	(5 * HZ)
#define CMDQ_DUMP_RATELIMIT_BURST	3
#define CMDQ_DUMP_SNAP_BUSY		0	/* bit of cmdq_dump.flags */

struct cmdq_dump_regs {
	u32 enable;
	u32 status;
	u32 pc;
	u32 end;
	u32 wait;
};

/* One-line state of a GCE thread */
struct cmdq_dump_brief {
	u32			idx;
	bool			list_read;	/* task list read under its lock */
	bool			regs_valid;	/* GCE was powered, regs were read */
	u32			task_nr;
	struct cmdq_dump_regs	regs;
	char			client[CMDQ_DUMP_NAME_LEN];
};

/*
 * Recorded instructions of a task: [0, head_nr) and
 * [win_first, win_first + win_nr), stored from cmdq_dump_snap.inst[inst_first].
 */
struct cmdq_dump_task {
	dma_addr_t		pa;
	size_t			size;
	bool			loop;
	u32			inst_first;
	u32			head_nr;
	u32			win_first;
	u32			win_nr;
};

struct cmdq_dump_snap {
	enum cmdq_dump_reason	reason;
	u32			reason_arg;
	u32			dropped;	/* dumps dropped before this one */
	struct cmdq_dump_brief	thr;
	u32			task_nr;	/* recorded tasks */
	struct cmdq_dump_task	task[CMDQ_DUMP_MAX_TASKS];
	u32			other_nr;
	struct cmdq_dump_brief	*other;		/* other busy threads */
	u32			inst_max;
	u32			inst_nr;
	u64			inst[];
};

struct cmdq_dump {
	struct cmdq		*cmdq;
	struct cmdq_dump_plat	plat;
	struct work_struct	work;		/* prints @snap */
	unsigned long		flags;
	struct ratelimit_state	rs;
	atomic_t		dropped;
	struct cmdq_dump_snap	*snap;
#ifdef CONFIG_DEBUG_FS
	struct dentry		*dir;
#endif
};

/* Same as cmdq_revert_gce_addr() in mtk-cmdq-mailbox.c */
static dma_addr_t cmdq_dump_reg_to_pa(const struct cmdq_dump *dump, u32 reg)
{
	return ((dma_addr_t)reg << dump->plat.shift) - dump->plat.mminfra_offset;
}

static bool cmdq_dump_is_secure(const struct cmdq_dump *dump, u32 idx)
{
	return idx >= dump->plat.secure_thread_min &&
	       idx < dump->plat.secure_thread_min + dump->plat.secure_thread_nr;
}

/* Print one line of a dump to debugfs if @s is set, or to the kernel log */
static __printf(3, 4) void cmdq_dump_out(struct cmdq_dump *dump,
					 struct seq_file *s,
					 const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	va_start(args, fmt);
	if (s) {
		seq_vprintf(s, fmt, args);
		seq_putc(s, '\n');
	} else {
		vaf.fmt = fmt;
		vaf.va = &args;
		dev_info(dump->cmdq->mbox.dev, "%pV\n", &vaf);
	}
	va_end(args);
}

/* Only read the GCE while it is already powered */
static bool cmdq_dump_pm_get(struct cmdq *cmdq)
{
	if (!IS_ENABLED(CONFIG_PM))
		return true;

	if (READ_ONCE(cmdq->suspended))
		return false;

	return pm_runtime_get_if_active(cmdq->mbox.dev) > 0;
}

static void cmdq_dump_pm_put(struct cmdq *cmdq)
{
	if (IS_ENABLED(CONFIG_PM))
		pm_runtime_put_autosuspend(cmdq->mbox.dev);
}

static void cmdq_dump_read_regs(struct cmdq_thread *thread,
				struct cmdq_dump_regs *regs)
{
	regs->enable = readl(thread->base + CMDQ_THR_ENABLE_TASK);
	regs->status = readl(thread->base + CMDQ_THR_CURR_STATUS);
	regs->pc = readl(thread->base + CMDQ_THR_CURR_ADDR);
	regs->end = readl(thread->base + CMDQ_THR_END_ADDR);
	regs->wait = readl(thread->base + CMDQ_THR_WAIT_TOKEN);
}

/* Caller holds chan->lock */
static void cmdq_dump_client_name(struct mbox_chan *chan, char *buf, size_t len)
{
	struct mbox_client *cl = chan->cl;

	strscpy(buf, cl && cl->dev ? dev_name(cl->dev) : "-", len);
}

static bool cmdq_dump_pc_in_task(const struct cmdq_dump_task *t, dma_addr_t pc)
{
	return pc >= t->pa && pc < t->pa + t->size;
}

/*
 * Pick at most @max of the @total instructions of @t: all of them if they
 * fit, otherwise a window around @pc if it is in the task, otherwise the
 * head and the tail of the task.
 */
static void cmdq_dump_pick(struct cmdq_dump_task *t, u32 total, u32 max,
			   bool pc_valid, dma_addr_t pc)
{
	u32 cur;

	t->head_nr = 0;
	t->win_first = 0;
	t->win_nr = min(total, max);
	if (total <= max)
		return;

	if (pc_valid && cmdq_dump_pc_in_task(t, pc)) {
		cur = (pc - t->pa) / CMDQ_INST_SIZE;
		t->win_first = cur > max / 2 ? cur - max / 2 : 0;
		t->win_first = min(t->win_first, total - max);
		return;
	}

	t->head_nr = max / 2;
	t->win_nr = max - t->head_nr;
	t->win_first = total - t->win_nr;
}

/*
 * Copy @thread into @snap: with @full, the instructions of all tasks up to
 * snap->inst_max, otherwise only the ones around PC of the task that PC is
 * in, or the head and tail of the first task if PC is in none of them.
 * Caller holds chan->lock of @thread, and keeps the GCE powered if
 * @powered.
 */
static void cmdq_dump_snapshot(struct cmdq_dump *dump,
			       struct cmdq_thread *thread,
			       struct mbox_chan *chan,
			       struct cmdq_dump_snap *snap, bool powered,
			       bool full)
{
	struct cmdq_dump_brief *thr = &snap->thr;
	struct cmdq_task *task;
	dma_addr_t pc = 0;
	u32 i, target = 0;

	memset(thr, 0, sizeof(*thr));
	thr->idx = thread - dump->cmdq->thread;
	thr->list_read = true;
	cmdq_dump_client_name(chan, thr->client, sizeof(thr->client));
	if (powered) {
		cmdq_dump_read_regs(thread, &thr->regs);
		thr->regs_valid = true;
		pc = cmdq_dump_reg_to_pa(dump, thr->regs.pc);
	}

	snap->task_nr = 0;
	list_for_each_entry(task, &thread->task_busy_list, list_entry) {
		struct cmdq_dump_task *t;

		thr->task_nr++;
		if (snap->task_nr >= CMDQ_DUMP_MAX_TASKS)
			continue;

		t = &snap->task[snap->task_nr];
		t->pa = task->pa_base;
		t->size = task->pkt->cmd_buf_size;
		t->loop = task->pkt->loop;
		if (thr->regs_valid && cmdq_dump_pc_in_task(t, pc))
			target = snap->task_nr;
		snap->task_nr++;
	}

	snap->inst_nr = 0;
	i = 0;
	list_for_each_entry(task, &thread->task_busy_list, list_entry) {
		struct cmdq_pkt *pkt = task->pkt;
		struct cmdq_dump_task *t;
		const u64 *va = pkt->va_base;
		u32 total = 0, max = 0;

		if (i >= snap->task_nr)
			break;

		t = &snap->task[i];
		/* cmd_buf_size may exceed buf_size, see cmdq_pkt_append_command() */
		if (va)
			total = min(pkt->cmd_buf_size, pkt->buf_size) / CMDQ_INST_SIZE;
		if (full || i == target) {
			max = snap->inst_max - snap->inst_nr;
			/* keep room for the task that PC is in */
			if (full && i < target)
				max -= min_t(u32, max, CMDQ_DUMP_AUTO_INSTS);
		}
		i++;
		cmdq_dump_pick(t, total, max, thr->regs_valid, pc);

		t->inst_first = snap->inst_nr;
		if (!total)
			continue;

		memcpy(&snap->inst[snap->inst_nr], va, t->head_nr * CMDQ_INST_SIZE);
		snap->inst_nr += t->head_nr;
		memcpy(&snap->inst[snap->inst_nr], va + t->win_first,
		       t->win_nr * CMDQ_INST_SIZE);
		snap->inst_nr += t->win_nr;
	}
}

/*
 * Brief state of the other busy threads, to see whether a thread waits for
 * an event that another one should set. Called with the channel lock of
 * @self held, so the locks of the other threads are only tried.
 */
static void cmdq_dump_collect_others(struct cmdq_dump *dump,
				     struct cmdq_thread *self,
				     struct cmdq_dump_snap *snap, bool powered)
{
	u32 i;

	snap->other_nr = 0;
	for (i = 0; i < dump->plat.thread_nr; i++) {
		struct cmdq_thread *thread = &dump->cmdq->thread[i];
		struct mbox_chan *chan = &dump->cmdq->mbox.chans[i];
		struct cmdq_dump_brief *b = &snap->other[snap->other_nr];
		unsigned long flags;

		if (thread == self || cmdq_dump_is_secure(dump, i))
			continue;

		memset(b, 0, sizeof(*b));
		b->idx = i;
		if (spin_trylock_irqsave(&chan->lock, flags)) {
			if (!chan->cl) {	/* not requested */
				spin_unlock_irqrestore(&chan->lock, flags);
				continue;
			}
			b->list_read = true;
			b->task_nr = list_count_nodes(&thread->task_busy_list);
			cmdq_dump_client_name(chan, b->client, sizeof(b->client));
			spin_unlock_irqrestore(&chan->lock, flags);
			if (!b->task_nr)
				continue;
		} else {
			strscpy(b->client, "?", sizeof(b->client));
		}

		if (powered) {
			cmdq_dump_read_regs(thread, &b->regs);
			b->regs_valid = true;
		}
		if (!b->list_read &&
		    !(b->regs_valid && (b->regs.enable & CMDQ_THR_ENABLED)))
			continue;

		snap->other_nr++;
	}
}

static void cmdq_dump_format_brief(struct cmdq_dump *dump,
				   const struct cmdq_dump_brief *b,
				   char *buf, size_t len)
{
	int n;

	n = scnprintf(buf, len, "client:%s tasks:", b->client);
	if (b->list_read)
		n += scnprintf(buf + n, len - n, "%u", b->task_nr);
	else
		n += scnprintf(buf + n, len - n, "?");

	if (b->regs_valid) {
		dma_addr_t pc = cmdq_dump_reg_to_pa(dump, b->regs.pc);
		dma_addr_t end = cmdq_dump_reg_to_pa(dump, b->regs.end);

		scnprintf(buf + n, len - n,
			  " enable:%#x status:%#x pc:%pad(raw:%#010x) end:%pad(raw:%#010x) wait_token:%#010x",
			  b->regs.enable, b->regs.status, &pc, b->regs.pc,
			  &end, b->regs.end, b->regs.wait);
	} else if (!b->list_read || b->task_nr) {
		scnprintf(buf + n, len - n, " regs:not-read(GCE not powered)");
	}
}

static void cmdq_dump_print_task(struct cmdq_dump *dump, struct seq_file *s,
				 const struct cmdq_dump_snap *snap, u32 i,
				 dma_addr_t pc, bool *pc_found)
{
	const struct cmdq_dump_task *t = &snap->task[i];
	const u64 *inst = &snap->inst[t->inst_first];
	u32 total = t->size / CMDQ_INST_SIZE;
	u32 idx = snap->thr.idx;
	u32 j, n, next = 0;

	cmdq_dump_out(dump, s, "thr%u: task[%u] pa:%pad size:%zu inst:%u%s",
		      idx, i, &t->pa, t->size, total, t->loop ? " loop" : "");

	for (j = 0; j < t->head_nr + t->win_nr; j++) {
		dma_addr_t pa;
		bool cur;

		n = j < t->head_nr ? j : t->win_first + j - t->head_nr;
		if (n > next)
			cmdq_dump_out(dump, s, "thr%u:   ... %u inst not shown",
				      idx, n - next);

		pa = t->pa + (dma_addr_t)n * CMDQ_INST_SIZE;
		cur = snap->thr.regs_valid && pa == pc;
		*pc_found |= cur;
		cmdq_dump_out(dump, s, "thr%u: %s[%03u] pa:%pad inst:%#018llx",
			      idx, cur ? ">>" : "  ", n, &pa, inst[j]);
		next = n + 1;
	}

	if (j && total > next)
		cmdq_dump_out(dump, s, "thr%u:   ... %u inst not shown",
			      idx, total - next);
}

static void cmdq_dump_print_snap(struct cmdq_dump *dump, struct seq_file *s,
				 const struct cmdq_dump_snap *snap)
{
	const struct cmdq_dump_brief *thr = &snap->thr;
	bool pc_found = false;
	dma_addr_t pc = 0;
	u32 idx = thr->idx;
	char *line;
	u32 i;

	switch (snap->reason) {
	case CMDQ_DUMP_DEBUGFS:
		cmdq_dump_out(dump, s, "thr%u: ===== dump begin: debugfs =====",
			      idx);
		break;
	case CMDQ_DUMP_ERROR:
		cmdq_dump_out(dump, s,
			      "thr%u: ===== dump begin: instruction error irq_flag:%#x =====",
			      idx, snap->reason_arg);
		break;
	case CMDQ_DUMP_FLUSH_TIMEOUT:
		cmdq_dump_out(dump, s, "thr%u: ===== dump begin: flush timeout =====",
			      idx);
		break;
	}

	line = kmalloc(CMDQ_DUMP_LINE_LEN, GFP_KERNEL);
	if (line) {
		cmdq_dump_format_brief(dump, thr, line, CMDQ_DUMP_LINE_LEN);
		cmdq_dump_out(dump, s, "thr%u: %s", idx, line);
	}
	cmdq_dump_out(dump, s, "thr%u: shift:%u mminfra_offset:%pad",
		      idx, dump->plat.shift, &dump->plat.mminfra_offset);

	if (thr->regs_valid)
		pc = cmdq_dump_reg_to_pa(dump, thr->regs.pc);

	for (i = 0; i < snap->task_nr; i++)
		cmdq_dump_print_task(dump, s, snap, i, pc, &pc_found);

	if (snap->task_nr < thr->task_nr)
		cmdq_dump_out(dump, s, "thr%u: %u more task(s) not shown",
			      idx, thr->task_nr - snap->task_nr);
	if (thr->regs_valid && thr->task_nr && !pc_found)
		cmdq_dump_out(dump, s, "thr%u: pc is not on any shown instruction",
			      idx);

	for (i = 0; line && i < snap->other_nr; i++) {
		cmdq_dump_format_brief(dump, &snap->other[i], line,
				       CMDQ_DUMP_LINE_LEN);
		cmdq_dump_out(dump, s, "thr%u: other thr%u %s",
			      idx, snap->other[i].idx, line);
	}

	if (snap->dropped)
		cmdq_dump_out(dump, s, "thr%u: %u dump(s) dropped before this one",
			      idx, snap->dropped);

	cmdq_dump_out(dump, s, "thr%u: ===== dump end =====", idx);
	kfree(line);
}

static void cmdq_dump_work_fn(struct work_struct *work)
{
	struct cmdq_dump *dump = container_of(work, struct cmdq_dump, work);

	cmdq_dump_print_snap(dump, NULL, dump->snap);
	clear_bit_unlock(CMDQ_DUMP_SNAP_BUSY, &dump->flags);
}

/*
 * Copy @thread and print it from a worker, so this can be called in IRQ
 * context. Caller holds thread->chan->lock.
 */
void cmdq_dump_auto(struct cmdq *cmdq, struct cmdq_thread *thread,
		    enum cmdq_dump_reason reason, u32 arg)
{
	struct cmdq_dump *dump = cmdq->dump;
	struct cmdq_dump_snap *snap;
	bool powered;

	if (!dump)
		return;

	if (test_and_set_bit_lock(CMDQ_DUMP_SNAP_BUSY, &dump->flags)) {
		atomic_inc(&dump->dropped);
		return;
	}

	if (!__ratelimit(&dump->rs)) {
		clear_bit_unlock(CMDQ_DUMP_SNAP_BUSY, &dump->flags);
		atomic_inc(&dump->dropped);
		return;
	}

	snap = dump->snap;
	snap->reason = reason;
	snap->reason_arg = arg;
	snap->dropped = atomic_xchg(&dump->dropped, 0);

	powered = cmdq_dump_pm_get(cmdq);
	cmdq_dump_snapshot(dump, thread, thread->chan, snap, powered, false);
	cmdq_dump_collect_others(dump, thread, snap, powered);
	if (powered)
		cmdq_dump_pm_put(cmdq);

	schedule_work(&dump->work);
}
EXPORT_SYMBOL_GPL(cmdq_dump_auto);

static void cmdq_dump_exit(void *data)
{
	struct cmdq_dump *dump = data;

	cancel_work_sync(&dump->work);
}

/*
 * The dump is optional: on failure cmdq->dump stays NULL and the driver
 * works without it.
 */
void cmdq_dump_init(struct cmdq *cmdq, const struct cmdq_dump_plat *plat)
{
	struct device *dev = cmdq->mbox.dev;
	struct cmdq_dump *dump;
	struct cmdq_dump_snap *snap;

	dump = devm_kzalloc(dev, sizeof(*dump), GFP_KERNEL);
	snap = devm_kzalloc(dev, struct_size(snap, inst, CMDQ_DUMP_AUTO_INSTS),
			    GFP_KERNEL);
	if (!dump || !snap)
		return;

	snap->inst_max = CMDQ_DUMP_AUTO_INSTS;
	snap->other = devm_kcalloc(dev, plat->thread_nr, sizeof(*snap->other),
				   GFP_KERNEL);
	if (!snap->other)
		return;

	dump->cmdq = cmdq;
	dump->plat = *plat;
	dump->snap = snap;
	INIT_WORK(&dump->work, cmdq_dump_work_fn);
	atomic_set(&dump->dropped, 0);
	ratelimit_state_init(&dump->rs, CMDQ_DUMP_RATELIMIT_INTERVAL,
			     CMDQ_DUMP_RATELIMIT_BURST);
	ratelimit_set_flags(&dump->rs, RATELIMIT_MSG_ON_RELEASE);

	if (devm_add_action_or_reset(dev, cmdq_dump_exit, dump))
		return;

	cmdq->dump = dump;
}
EXPORT_SYMBOL_GPL(cmdq_dump_init);

#ifdef CONFIG_DEBUG_FS
/* "cmdq" directory shared by all GCEs, removed with the last one */
static DEFINE_MUTEX(cmdq_dbg_lock);
static struct dentry *cmdq_dbg_root;
static unsigned int cmdq_dbg_users;

static struct cmdq_dump_snap *cmdq_dbg_snap_alloc(void)
{
	struct cmdq_dump_snap *snap;

	snap = kvzalloc(struct_size(snap, inst, CMDQ_DUMP_DEBUGFS_INSTS),
			GFP_KERNEL);
	if (snap)
		snap->inst_max = CMDQ_DUMP_DEBUGFS_INSTS;

	return snap;
}

/* Returns false if @thread is not requested or idle */
static bool cmdq_dbg_snapshot(struct cmdq_dump *dump,
			      struct cmdq_thread *thread,
			      struct mbox_chan *chan,
			      struct cmdq_dump_snap *snap, bool powered)
{
	unsigned long flags;
	bool busy;

	spin_lock_irqsave(&chan->lock, flags);
	busy = chan->cl && !list_empty(&thread->task_busy_list);
	if (busy) {
		snap->reason = CMDQ_DUMP_DEBUGFS;
		cmdq_dump_snapshot(dump, thread, chan, snap, powered, true);
	}
	spin_unlock_irqrestore(&chan->lock, flags);

	return busy;
}

static int cmdq_dbg_summary_show(struct seq_file *s, void *unused)
{
	struct cmdq_dump *dump = s->private;
	struct cmdq *cmdq = dump->cmdq;
	bool powered;
	char *line;
	u32 i;

	line = kmalloc(CMDQ_DUMP_LINE_LEN, GFP_KERNEL);
	if (!line)
		return -ENOMEM;

	seq_printf(s, "threads:%u shift:%u mminfra_offset:%pad dropped:%d\n",
		   dump->plat.thread_nr, dump->plat.shift,
		   &dump->plat.mminfra_offset, atomic_read(&dump->dropped));

	powered = cmdq_dump_pm_get(cmdq);
	for (i = 0; i < dump->plat.thread_nr; i++) {
		struct cmdq_thread *thread = &cmdq->thread[i];
		struct mbox_chan *chan = &cmdq->mbox.chans[i];
		struct cmdq_dump_brief b = { .idx = i, .list_read = true };
		bool secure = cmdq_dump_is_secure(dump, i);
		unsigned long flags;

		spin_lock_irqsave(&chan->lock, flags);
		if (!chan->cl) {	/* not requested */
			spin_unlock_irqrestore(&chan->lock, flags);
			continue;
		}
		cmdq_dump_client_name(chan, b.client, sizeof(b.client));
		/* tasks of secure threads are kept by mtk-cmdq-sec-mailbox.c */
		if (!secure)
			b.task_nr = list_count_nodes(&thread->task_busy_list);
		spin_unlock_irqrestore(&chan->lock, flags);

		if (secure) {
			seq_printf(s, "thr%u: client:%s secure, not dumped\n",
				   i, b.client);
			continue;
		}

		if (b.task_nr && powered) {
			cmdq_dump_read_regs(thread, &b.regs);
			b.regs_valid = true;
		}
		cmdq_dump_format_brief(dump, &b, line, CMDQ_DUMP_LINE_LEN);
		seq_printf(s, "thr%u: %s\n", i, line);
	}
	if (powered)
		cmdq_dump_pm_put(cmdq);

	kfree(line);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cmdq_dbg_summary);

static int cmdq_dbg_dump_show(struct seq_file *s, void *unused)
{
	struct cmdq_dump *dump = s->private;
	struct cmdq *cmdq = dump->cmdq;
	struct cmdq_dump_snap *snap;
	u32 i, busy = 0;
	bool powered;

	snap = cmdq_dbg_snap_alloc();
	if (!snap)
		return -ENOMEM;

	powered = cmdq_dump_pm_get(cmdq);
	for (i = 0; i < dump->plat.thread_nr; i++) {
		struct cmdq_thread *thread = &cmdq->thread[i];
		struct mbox_chan *chan = &cmdq->mbox.chans[i];

		if (cmdq_dump_is_secure(dump, i))
			continue;

		if (cmdq_dbg_snapshot(dump, thread, chan, snap, powered)) {
			cmdq_dump_print_snap(dump, s, snap);
			busy++;
		}
		/* seq_read_iter() retries with a larger buffer */
		if (seq_has_overflowed(s))
			break;
	}
	if (powered)
		cmdq_dump_pm_put(cmdq);

	if (!busy)
		seq_puts(s, "no busy thread\n");

	kvfree(snap);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cmdq_dbg_dump);

/* Called last in probe, so the files only appear once the GCE is set up */
void cmdq_dump_debugfs_init(struct cmdq *cmdq)
{
	struct cmdq_dump *dump = cmdq->dump;

	if (!dump)
		return;

	mutex_lock(&cmdq_dbg_lock);
	if (!cmdq_dbg_users++)
		cmdq_dbg_root = debugfs_create_dir("cmdq", NULL);
	dump->dir = debugfs_create_dir(dev_name(cmdq->mbox.dev), cmdq_dbg_root);
	mutex_unlock(&cmdq_dbg_lock);

	debugfs_create_file("summary", 0444, dump->dir, dump,
			    &cmdq_dbg_summary_fops);
	debugfs_create_file("dump", 0444, dump->dir, dump, &cmdq_dbg_dump_fops);
}
EXPORT_SYMBOL_GPL(cmdq_dump_debugfs_init);

/* Waits for the readers, so it must run before the clocks are turned off */
void cmdq_dump_debugfs_exit(struct cmdq *cmdq)
{
	struct cmdq_dump *dump = cmdq->dump;

	if (!dump || !dump->dir)
		return;

	debugfs_remove_recursive(dump->dir);
	dump->dir = NULL;

	mutex_lock(&cmdq_dbg_lock);
	if (!--cmdq_dbg_users) {
		debugfs_remove(cmdq_dbg_root);
		cmdq_dbg_root = NULL;
	}
	mutex_unlock(&cmdq_dbg_lock);
}
EXPORT_SYMBOL_GPL(cmdq_dump_debugfs_exit);
#endif /* CONFIG_DEBUG_FS */

MODULE_DESCRIPTION("MediaTek CMDQ mailbox GCE thread dump");
MODULE_LICENSE("GPL");
