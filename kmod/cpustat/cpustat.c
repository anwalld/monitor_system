// SPDX-License-Identifier: GPL-2.0
/*
 * cpustat：定时把每核累计空闲时间写进一块只读共享页，用户态 mmap /dev/cpustat 后
 * 按 seq 协议直接读取，不用系统调用、不用解析 /proc/stat 文本。
 *
 * - 共享页：vmalloc_user 分配，remap_vmalloc_range 映射，只允许只读映射。
 * - 刷新：hrtimer（HRTIMER_MODE_REL_SOFT，回调在软中断里），定时器是共享页唯一写者。
 * - 周期：模块参数 interval_us（默认 1 秒）；ioctl 为每个打开文件续租，
 *   取未过期租约的最短周期，即使映射尚未释放也会到期回落。
 */

#include <linux/cpumask.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tick.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/vmalloc.h>

#include "cpustat_uapi.h"

static unsigned int interval_us = CPUSTAT_DEFAULT_INTERVAL_US;
module_param(interval_us, uint, 0444);
MODULE_PARM_DESC(interval_us, "default refresh interval in microseconds (>= 1000)");

static struct cpustat_shm *shm;
static size_t shm_size;
static u32 effective_interval_us;
static u32 active_period_us;
static u64 next_refresh_ns;
static struct hrtimer timer;

struct cpustat_lease {
	struct list_head active;
	u64 expires_ns;
	u32 interval_us;
};

static LIST_HEAD(leases);
static DEFINE_SPINLOCK(leases_lock);

/* 只在 init（定时器启动前）和定时器回调里调用；同一个 hrtimer 的回调不会并发执行。 */
static void refresh(u32 period_us)
{
	int cpu;

	WRITE_ONCE(shm->seq, shm->seq + 1); /* 变奇数：开始写 */
	smp_wmb();
	for_each_online_cpu(cpu) {
		struct cpustat_core *c;
		u64 t = 0;

		if (cpu >= CPUSTAT_MAX_CPU)
			break;
		c = &shm->cpu[cpu];
		c->idle_us = get_cpu_idle_time_us(cpu, NULL);
		c->iowait_us = get_cpu_iowait_time_us(cpu, &t);
		c->stamp_us = t;
	}
	shm->ncpu = min_t(u32, nr_cpu_ids, CPUSTAT_MAX_CPU);
	shm->interval_us = period_us;
	smp_wmb();
	WRITE_ONCE(shm->seq, shm->seq + 1); /* 变偶数：写完 */
}

/* 持 leases_lock；到期时只摘链，内存仍归打开文件所有，可再次续租。 */
static u64 update_leases(u64 now)
{
	struct cpustat_lease *lease, *next;
	u64 earliest = U64_MAX;
	u32 shortest = U32_MAX;

	list_for_each_entry_safe(lease, next, &leases, active) {
		if (lease->expires_ns <= now) {
			list_del_init(&lease->active);
			continue;
		}
		earliest = min(earliest, lease->expires_ns);
		shortest = min(shortest, lease->interval_us);
	}
	effective_interval_us = list_empty(&leases) ? interval_us : shortest;
	return earliest;
}

static enum hrtimer_restart on_timer(struct hrtimer *t)
{
	unsigned long flags;
	u64 now, earliest, period_ns;
	u32 period_us;
	bool due;

	spin_lock_irqsave(&leases_lock, flags);
	now = ktime_get_ns();
	earliest = update_leases(now);
	period_us = effective_interval_us;
	period_ns = (u64)period_us * NSEC_PER_USEC;
	if (active_period_us != period_us) {
		next_refresh_ns = now;
		active_period_us = period_us;
	}
	due = now >= next_refresh_ns;
	if (due) {
		/* 跳过已错过的周期，但不把每次唤醒的延迟累加到采样相位。 */
		next_refresh_ns += (div64_u64(now - next_refresh_ns, period_ns) + 1) * period_ns;
	}
	/* ioctl 可能已把执行中的定时器入队；用 start 安全地重新排程。 */
	hrtimer_start(t, ns_to_ktime(min(earliest, next_refresh_ns)), HRTIMER_MODE_ABS_SOFT);
	spin_unlock_irqrestore(&leases_lock, flags);
	if (due)
		refresh(period_us);
	return HRTIMER_NORESTART;
}

/* 持 leases_lock；续租或关闭可改变周期或最早到期时间，唤醒定时器重新排程。 */
static void reschedule(void)
{
	update_leases(ktime_get_ns());
	hrtimer_start(&timer, 0, HRTIMER_MODE_REL_SOFT);
}

static int cpustat_open(struct inode *inode, struct file *file)
{
	struct cpustat_lease *lease = kzalloc(sizeof(*lease), GFP_KERNEL);

	if (!lease)
		return -ENOMEM;
	INIT_LIST_HEAD(&lease->active);
	file->private_data = lease;
	return 0;
}

static int cpustat_release(struct inode *inode, struct file *file)
{
	struct cpustat_lease *lease = file->private_data;
	unsigned long flags;

	spin_lock_irqsave(&leases_lock, flags);
	if (!list_empty(&lease->active)) {
		list_del_init(&lease->active);
		reschedule();
	}
	spin_unlock_irqrestore(&leases_lock, flags);
	kfree(lease);
	return 0;
}

static int cpustat_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start;

	if (vma->vm_pgoff != 0 || len > shm_size)
		return -EINVAL;
	if (vma->vm_flags & VM_WRITE)
		return -EACCES;
	vm_flags_clear(vma, VM_MAYWRITE); /* mprotect 也加不上写权限 */
	return remap_vmalloc_range(vma, shm, 0);
}

static long cpustat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct cpustat_lease *lease = file->private_data;
	unsigned long flags;
	u32 us;

	if (cmd != CPUSTAT_SET_INTERVAL)
		return -ENOTTY;
	if (get_user(us, (u32 __user *)arg))
		return -EFAULT;
	if (us < CPUSTAT_MIN_INTERVAL_US)
		return -EINVAL;

	spin_lock_irqsave(&leases_lock, flags);
	lease->interval_us = us;
	lease->expires_ns = ktime_get_ns() + (u64)CPUSTAT_LEASE_TTL_MS * NSEC_PER_MSEC;
	if (list_empty(&lease->active))
		list_add(&lease->active, &leases);
	reschedule();
	spin_unlock_irqrestore(&leases_lock, flags);
	return 0;
}

static const struct file_operations cpustat_fops = {
	.owner = THIS_MODULE, /* 有进程打开或映射着时模块卸不掉 */
	.open = cpustat_open,
	.release = cpustat_release,
	.mmap = cpustat_mmap,
	.unlocked_ioctl = cpustat_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice cpustat_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "cpustat",
	.fops = &cpustat_fops,
	.mode = 0440, /* 组由 udev 规则改为 lm */
};

static int __init cpustat_init(void)
{
	int ret;

	if (get_cpu_idle_time_us(0, NULL) == (u64)-1) {
		pr_err("cpustat: idle time unavailable, kernel needs NO_HZ (CONFIG_NO_HZ_COMMON=y, no nohz=off)\n");
		return -ENODEV;
	}
	if (interval_us < CPUSTAT_MIN_INTERVAL_US) {
		pr_err("cpustat: interval_us=%u is below %u\n", interval_us, CPUSTAT_MIN_INTERVAL_US);
		return -EINVAL;
	}

	shm_size = PAGE_ALIGN(sizeof(*shm));
	shm = vmalloc_user(shm_size); /* 已清零 */
	if (!shm)
		return -ENOMEM;

	effective_interval_us = interval_us;
	active_period_us = interval_us;
	refresh(interval_us); /* 设备出现时就有数据 */

	/* 6.13 起有 hrtimer_setup，6.15 删除了 hrtimer_init */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 13, 0)
	hrtimer_setup(&timer, on_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS_SOFT);
#else
	hrtimer_init(&timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS_SOFT);
	timer.function = on_timer;
#endif
	next_refresh_ns = ktime_get_ns() + (u64)interval_us * NSEC_PER_USEC;
	hrtimer_start(&timer, ns_to_ktime(next_refresh_ns), HRTIMER_MODE_ABS_SOFT);

	ret = misc_register(&cpustat_dev);
	if (ret) {
		hrtimer_cancel(&timer);
		vfree(shm);
		shm = NULL;
		return ret;
	}
	pr_info("cpustat: loaded, ncpu=%u interval=%uus shm=%zu bytes\n", shm->ncpu, interval_us,
		shm_size);
	return 0;
}

static void __exit cpustat_exit(void)
{
	misc_deregister(&cpustat_dev);
	hrtimer_cancel(&timer);
	vfree(shm);
	shm = NULL;
	pr_info("cpustat: unloaded\n");
}

module_init(cpustat_init);
module_exit(cpustat_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("anwalld");
MODULE_DESCRIPTION("Per-CPU idle time exported through a read-only shared page");
