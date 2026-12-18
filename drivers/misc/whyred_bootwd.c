// SPDX-License-Identifier: GPL-2.0
/*
 * whyred_bootwd: kernel-side boot watchdog used during bring-up.
 *
 *  - a kthread that arms the APCS (kpss) hardware watchdog and pets it
 *    while the kthread runs, so a dead kernel still resets the SoC
 *    unattended, but a slow healthy boot is not killed at arm+31 s.
 *    After whyred.bootwd=<s> without a zygote it stops petting.  The APCS
 *    watchdog lives in the always-on block, so it resets even when every
 *    CPU is stuck on a hung interconnect.
 *
 *  - whyred.dump=<s>[,<s>...]: timed all-CPU backtraces.  With
 *    CONFIG_ARM64_PSEUDO_NMI + irqchip.gicv3_pseudo_nmi=1 +
 *    nmi_backtrace.backtrace_idle=1 this reaches a CPU that sits with
 *    interrupts masked, which is exactly the CPU we need to see.
 *
 * Enabled only when the bootloader passes whyred.bootwd=<seconds>.
 *
 * exp122: whyred.dump takes a comma separated list (12,15,18,21) so the
 * dump can bracket the moment the boot wedges, and whyred.bite is clamped
 * to the 20-bit APCS counter (max 31 s) and above the bark time; a value
 * like 75 s truncates to 11 s < bark and silently disables the reset.
 */

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/nmi.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic.h>
#include <linux/psci.h>
#include <uapi/linux/psci.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/watchdog.h>

#include <asm/irq.h>
#include <asm/memory.h>
#include <asm/processor.h>
#include <linux/sched/task_stack.h>
#include <linux/string.h>

/* qcom,kpss-wdt register layout, same as drivers/watchdog/qcom-wdt.c */
#define KPSS_WDT_RST		0x04
#define KPSS_WDT_EN		0x08
#define KPSS_WDT_STS		0x0c
#define KPSS_WDT_BARK_TIME	0x10
#define KPSS_WDT_BITE_TIME	0x14
#define KPSS_WDT_ENABLE		BIT(0)
#define KPSS_WDT_BASE		0x17817000
#define KPSS_WDT_RATE		32764
#define KPSS_WDT_MAX_TICKS	0xfffff

#define BOOTWD_BARK_S		15
#define BOOTWD_BITE_MAX_S	31
#define BOOTWD_DUMP_MAX		8

static unsigned int bootwd_timeout;
static unsigned int bootwd_bite = 20;
static unsigned int bootwd_dumps[BOOTWD_DUMP_MAX];
static int bootwd_nr_dumps;
static void __iomem *bootwd_wdt;
static bool bootwd_wdt_armed;

static int __init whyred_bootwd_setup(char *str)
{
	if (str && kstrtouint(str, 0, &bootwd_timeout))
		pr_warn("whyred-bootwd: bad whyred.bootwd value\n");

	return 1;
}
early_param("whyred.bootwd", whyred_bootwd_setup);

static int __init whyred_dump_setup(char *str)
{
	char *p = str;
	int n = 0;

	if (!str)
		return 1;

	while (*p && n < BOOTWD_DUMP_MAX) {
		char *end;
		unsigned int v;

		v = simple_strtoul(p, &end, 10);
		if (end == p)
			break;
		if (v)
			bootwd_dumps[n++] = v;
		p = end;
		if (*p != ',')
			break;
		p++;
	}

	bootwd_nr_dumps = n;
	if (!n)
		pr_warn("whyred-bootwd: bad whyred.dump value\n");

	return 1;
}
early_param("whyred.dump", whyred_dump_setup);

static int __init whyred_bite_setup(char *str)
{
	unsigned int v;

	if (!str || kstrtouint(str, 0, &v) || !v)
		return 1;

	/* The APCS counter is 20 bits; a larger value is truncated by the
	 * hardware and can end up below the bark time, which disables the
	 * reset entirely (exp121: bite=75 truncated to 11 s < bark 15 s). */
	if (v > BOOTWD_BITE_MAX_S) {
		pr_warn("whyred-bootwd: bite %us clamped to %us\n", v,
			BOOTWD_BITE_MAX_S);
		v = BOOTWD_BITE_MAX_S;
	}
	/* A bite at or below the bark makes the watchdog bark-only. */
	if (v <= BOOTWD_BARK_S) {
		pr_warn("whyred-bootwd: bite %us below bark, using %us\n", v,
			BOOTWD_BARK_S + 1);
		v = BOOTWD_BARK_S + 1;
	}
	bootwd_bite = v;

	return 1;
}
early_param("whyred.bite", whyred_bite_setup);

#define BOOTWD_SCAN_MAX		8
#define BOOTWD_CHAIN_MAX	48

static unsigned int bootwd_scans[BOOTWD_SCAN_MAX];
static int bootwd_nr_scans;

static int __init whyred_scan_setup(char *str)
{
	char *p = str;
	int n = 0;

	if (!str)
		return 1;

	while (*p && n < BOOTWD_SCAN_MAX) {
		char *end;
		unsigned int v;

		v = simple_strtoul(p, &end, 10);
		if (end == p)
			break;
		if (v)
			bootwd_scans[n++] = v;
		p = end;
		if (*p != ',')
			break;
		p++;
	}

	bootwd_nr_scans = n;
	return 1;
}
early_param("whyred.scan", whyred_scan_setup);

extern char _stext[], _etext[];

static bool bootwd_text(unsigned long v)
{
	return v >= (unsigned long)_stext && v < (unsigned long)_etext;
}

/*
 * Read the kernel stack of whatever runs on @cpu without needing that CPU
 * to take an IPI/NMI (a CPU spinning with IRQs masked never answers one).
 * The stack is scanned for {fp,lr} frame records; the longest valid chain
 * is the live call chain of the spinning task.  Task is pinned with a
 * reference so the stack cannot be freed under us.
 */
static void bootwd_scan_cpu(unsigned int cpu)
{
	struct task_struct *g, *t, *p = NULL;
	unsigned long base, top, sp, fp, pc, addr;
	unsigned long chain[BOOTWD_CHAIN_MAX], best[BOOTWD_CHAIN_MAX];
	unsigned long best_start = 0;
	unsigned int best_len = 0, len, i, n = 0;
	unsigned long f, next, lr;

	rcu_read_lock();
	for_each_process_thread(g, t) {
		if (task_cpu(t) == cpu && READ_ONCE(t->on_cpu)) {
			p = t;
			break;
		}
	}
	if (!p) {
		for_each_process_thread(g, t) {
			if (task_cpu(t) == cpu &&
			    READ_ONCE(t->__state) == TASK_RUNNING) {
				p = t;
				break;
			}
		}
	}
	if (!p) {
		/*
		 * exp126 showed cpu5/cpu0/cpu4 as "no running task" because idle
		 * tasks are not in for_each_process_thread().  Dump the real idle
		 * task too: it tells us whether the CPU is in cpu_idle_poll or
		 * parked in a PSCI idle state with no timer/IPI delivery.
		 */
		p = idle_task(cpu);
	}
	if (!p) {
		rcu_read_unlock();
		pr_info("whyred-scan: cpu%u no running task\n", cpu);
		return;
	}
	/*
	 * exp127: the search loops above find a task without taking a
	 * reference, and the old code only took one in the idle branch.
	 * put_task_struct() at the end then dropped the live task refcount to
	 * zero on cpu0 (task=cat) and the kernel hung at t=22 s, so the APCS
	 * watchdog reset the phone.  Take the reference once here, for every
	 * path that reaches the dump.
	 */
	get_task_struct(p);
	rcu_read_unlock();
	base = (unsigned long)task_stack_page(p);
	top = base + THREAD_SIZE;
	sp = READ_ONCE(p->thread.cpu_context.sp);
	fp = READ_ONCE(p->thread.cpu_context.fp);
	pc = READ_ONCE(p->thread.cpu_context.pc);
	pr_info("whyred-scan: cpu%u task=%s/%d on_cpu=%d state=%ld base=%016lx sp=%016lx fp=%016lx pc=%pS\n",
		cpu, p->comm, task_pid_nr(p), READ_ONCE(p->on_cpu),
		(long)READ_ONCE(p->__state), base, sp, fp, (void *)pc);

	if (!base) {
		pr_info("whyred-scan: cpu%u no stack\n", cpu);
		goto out;
	}

	for (addr = base; addr + 16 <= top; addr += 16) {
		f = addr;
		len = 0;
		while (f >= base && f + 16 <= top && len < BOOTWD_CHAIN_MAX) {
			next = READ_ONCE(*(unsigned long *)f);
			lr = READ_ONCE(*(unsigned long *)(f + 8));
			if (!bootwd_text(lr))
				break;
			chain[len++] = lr;
			if (next <= f || next >= top)
				break;
			f = next;
		}
		if (len > best_len) {
			best_len = len;
			best_start = addr;
			memcpy(best, chain, len * sizeof(unsigned long));
		}
	}

	pr_info("whyred-scan: cpu%u chain len=%u start=%016lx\n",
		cpu, best_len, best_start);
	for (i = 0; i < best_len; i++)
		pr_info("  %2u: %pS\n", i, (void *)best[i]);

	if (sp >= base && sp < top + 8) {
		for (addr = sp & ~7UL; addr >= base && n < 32; addr -= 8) {
			lr = READ_ONCE(*(unsigned long *)addr);
			if (bootwd_text(lr)) {
				pr_info("  sp-%04lx: %pS\n", sp - addr,
					(void *)lr);
				n++;
			}
			if (addr < base + 8)
				break;
		}
	}
out:
	put_task_struct(p);
}

static void bootwd_wdt_arm(void)
{
	u32 bark = BOOTWD_BARK_S * KPSS_WDT_RATE;
	u32 bite = min_t(u32, bootwd_bite * KPSS_WDT_RATE, KPSS_WDT_MAX_TICKS);

	writel(0, bootwd_wdt + KPSS_WDT_EN);
	writel(1, bootwd_wdt + KPSS_WDT_RST);
	writel(bark, bootwd_wdt + KPSS_WDT_BARK_TIME);
	writel(bite, bootwd_wdt + KPSS_WDT_BITE_TIME);
	writel(KPSS_WDT_ENABLE, bootwd_wdt + KPSS_WDT_EN);
	/* read back, both as a barrier and to catch a dead bus early */
	bootwd_wdt_armed = true;
	pr_info("whyred-bootwd: wdt en=%08x sts=%08x bark=%08x bite=%08x\n",
		readl(bootwd_wdt + KPSS_WDT_EN),
		readl(bootwd_wdt + KPSS_WDT_STS),
		readl(bootwd_wdt + KPSS_WDT_BARK_TIME),
		readl(bootwd_wdt + KPSS_WDT_BITE_TIME));
}

static int __init bootwd_wdt_init(void)
{
	struct device_node *np;
	struct resource res;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "qcom,kpss-wdt");
	if (!np)
		return -ENODEV;

	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ret;

	if (res.start != KPSS_WDT_BASE)
		return -ENODEV;

	bootwd_wdt = ioremap(res.start, resource_size(&res));
	if (!bootwd_wdt)
		return -ENOMEM;

	bootwd_wdt_arm();
	pr_info("whyred-bootwd: APCS watchdog armed (bark %us bite %us)\n",
		BOOTWD_BARK_S, bootwd_bite);

	return 0;
}

static bool bootwd_userspace_up(void)
{
	struct task_struct *p;
	bool up = false;

	/*
	 * exp126: a transient zygote used to latch userspace_up and disabled the
	 * deadline forever, so a boot that died between zygote and system_server
	 * never reset.  Only system_server means the boot really moved on.
	 */
	rcu_read_lock();
	for_each_process(p) {
		if (!strcmp(p->comm, "system_server")) {
			up = true;
			break;
		}
	}
	rcu_read_unlock();

	return up;
}

static int bootwd_thread(void *unused)
{
	unsigned long start = jiffies;
	unsigned long dump_j[BOOTWD_DUMP_MAX];
	unsigned long deadline = start + (unsigned long)bootwd_timeout * HZ;
	unsigned long next_up_check = start;
	unsigned int last_hb = 0;
	bool fired[BOOTWD_DUMP_MAX] = { };
	bool scan_fired[BOOTWD_SCAN_MAX] = { };
	unsigned long scan_j[BOOTWD_SCAN_MAX];
	bool userspace_up = false;
	int i, cpu;

	for (i = 0; i < bootwd_nr_dumps; i++)
		dump_j[i] = start + msecs_to_jiffies(bootwd_dumps[i] * 1000 + 1);

	for (i = 0; i < bootwd_nr_scans; i++)
		scan_j[i] = start + msecs_to_jiffies(bootwd_scans[i] * 1000 + 1);

	for (;;) {
		unsigned int elapsed = jiffies_to_msecs(jiffies - start) / 1000;

		if (elapsed == 0 || elapsed / 30 != last_hb) {
			last_hb = elapsed / 30;
			pr_info("whyred-bootwd: alive t=%us\n", elapsed);
		}

		/* exp125: pet the APCS watchdog while this thread runs.  The
		 * exp122-124 "freezes" were this watchdog biting at arm+31 s
		 * (minilog had merely blocked on eMMC fsync during e2fsck),
		 * so an unpetted bite killed healthy boots at ~36 s.  If the
		 * kernel really dies this thread stops and the bite still
		 * resets the SoC unattended.
		 */
		if (bootwd_wdt_armed)
			writel(1, bootwd_wdt + KPSS_WDT_RST);

		if (time_after_eq(jiffies, next_up_check)) {
			next_up_check = jiffies + HZ;
			if (!userspace_up && bootwd_userspace_up()) {
				userspace_up = true;
				pr_info("whyred-bootwd: zygote seen, watchdog keeps petting\n");
			}
		}

		for (i = 0; i < bootwd_nr_dumps; i++) {
			if (fired[i] || time_before(jiffies, dump_j[i]))
				continue;
			fired[i] = true;
			pr_emerg("whyred-bootwd: === dump all CPUs at t=%us (marker %us) ===\n",
				 elapsed, bootwd_dumps[i]);
			trigger_all_cpu_backtrace();
			pr_emerg("whyred-bootwd: === dump done at t=%us ===\n",
				 jiffies_to_msecs(jiffies - start) / 1000);
		}

		/* exp126: phone-only stack probe.  QEMU has no kpss-wdt, so
		 * bootwd_wdt_armed is false there and the strict stages are not
		 * flooded with 8 stack scans. */
		if (bootwd_wdt_armed) {
			for (i = 0; i < bootwd_nr_scans; i++) {
				if (scan_fired[i] ||
				    time_before(jiffies, scan_j[i]))
					continue;
				scan_fired[i] = true;
				pr_emerg("whyred-scan: === stack scan at t=%us (marker %us) ===\n",
					 elapsed, bootwd_scans[i]);
				for_each_online_cpu(cpu)
					bootwd_scan_cpu(cpu);
				pr_emerg("whyred-scan: === scan done t=%us ===\n",
					 jiffies_to_msecs(jiffies - start) / 1000);
			}
		}

		if (!userspace_up && time_after(jiffies, deadline)) {
			if (!bootwd_wdt_armed) {
				/* QEMU: no kpss-wdt, panic so strict stage 3 sees it. */
				pr_emerg("whyred-bootwd: no zygote after %us, panic now\n",
					 bootwd_timeout);
				panic("whyred-bootwd: userspace stalled, no zygote\n");
			}

			/*
			 * exp126: stop petting the APCS watchdog did NOT reset the
			 * phone even 5 minutes later (the p55 log ends 5 min after
			 * "stop petting" with the SoC still alive), so do not rely on
			 * it when this thread can still run.  PSCI SYSTEM_RESET
			 * resets the whole SoC even with another CPU stuck; it also
			 * bypasses arm64 smp_send_stop(), which would wait forever
			 * for the stuck CPU.
			 */
			pr_emerg("whyred-bootwd: no system_server after %us, PSCI reset\n",
				 bootwd_timeout);
			arm_smccc_smc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0,
				      NULL);
			pr_emerg("whyred-bootwd: PSCI SYSTEM_RESET returned, stop petting\n");
			/* Last resort: let the APCS bite. */
			for (;;)
				msleep(1000);
		}

		msleep(250);
	}

	return 0;
}

static int __init whyred_bootwd_init(void)
{
	char dumps[64];
	int i, off = 0;

	if (!bootwd_timeout)
		return 0;

	bootwd_wdt_init();

	for (i = 0; i < bootwd_nr_dumps && off < (int)sizeof(dumps) - 8; i++)
		off += scnprintf(dumps + off, sizeof(dumps) - off, "%s%u",
				 i ? "," : "", bootwd_dumps[i]);
	if (!off)
		strscpy(dumps, "off", sizeof(dumps));

	pr_info("whyred-bootwd: armed for %us (hw wdt %s, bite %us, dump %s)\n",
		bootwd_timeout, bootwd_wdt_armed ? "on" : "off", bootwd_bite,
		dumps);
	kthread_run(bootwd_thread, NULL, "whyred-bootwd");

	return 0;
}
late_initcall(whyred_bootwd_init);
