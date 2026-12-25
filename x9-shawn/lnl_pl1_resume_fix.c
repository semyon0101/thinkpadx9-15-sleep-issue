// SPDX-License-Identifier: GPL-2.0
/*
 * Prototype workaround: Lunar Lake PL1 clamp after long s2idle.
 *
 * While the SoC is in S0ix the package energy counter keeps counting, and on
 * exit the whole sleep's energy lands in the PL1 running average at once.  With
 * the usual 28 s time window the average then needs tens of seconds to fall
 * back under PL1, and the package runs at its lowest frequency meanwhile.
 *
 * Right after s2idle exit, shrink the PL1 time window briefly so the bogus
 * average drains, then put the original window back.  The PL1 limit itself is
 * never changed.
 *
 * The MMIO copy of the limit lives behind the processor thermal PCI device,
 * which still reads all-ones in the s2idle exit hook, so a worker waits for it
 * to come back and pulses both copies then.  By that time the firmware has
 * already credited the sleep energy (it does so a few ms after exit), so the
 * average is inflated by energy / original window, not energy / pulse window.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include <asm/cpu_device_id.h>
#include <asm/intel-family.h>
#include <asm/msr.h>

#define LNL_THERMAL_DID		0x641d
#define MCHBAR_PKG_POWER_LIMIT	0x59a0

#define PL1_ENABLE		BIT_ULL(15)
#define PL1_TIME_WINDOW		GENMASK_ULL(23, 17)
#define MMIO_PL1_LOCK		BIT_ULL(31)
#define MSR_PL_LOCK		BIT_ULL(63)

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Pulse the PL1 time window on s2idle exit");

static unsigned int pulse_raw;
module_param(pulse_raw, uint, 0644);
MODULE_PARM_DESC(pulse_raw, "Raw 7-bit time window used during the pulse (0 = shortest)");

static unsigned int hold_ms = 250;
module_param(hold_ms, uint, 0644);
MODULE_PARM_DESC(hold_ms, "How long the short window is held, in ms");

static bool use_mmio = true;
module_param(use_mmio, bool, 0644);
static bool use_msr = true;
module_param(use_msr, bool, 0644);
static bool msr_early;
module_param(msr_early, bool, 0644);
MODULE_PARM_DESC(msr_early, "Pulse the MSR window in the exit hook instead of with the MMIO copy");

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Load on CPUs other than Lunar Lake");

static unsigned int pulses;
module_param(pulses, uint, 0444);
static unsigned int fixups;
module_param(fixups, uint, 0444);
static unsigned int last_mmio_delay_us;
module_param(last_mmio_delay_us, uint, 0444);
MODULE_PARM_DESC(last_mmio_delay_us, "s2idle exit to MMIO pulse, last resume (0 = MMIO not pulsed)");
static unsigned int last_sleep_energy_mj;
module_param(last_sleep_energy_mj, uint, 0444);
MODULE_PARM_DESC(last_sleep_energy_mj, "Package energy counted across the last s2idle, in mJ");

static struct pci_dev *thermal_pdev;
static void __iomem *mmio_reg;
static u64 mmio_saved, msr_saved;
static bool mmio_pulsed, msr_pulsed;
static ktime_t exit_time;
static u64 energy_before, energy_at_exit;
static unsigned int energy_shift;

/* Package energy since the exit hook, sampled while waiting for the MMIO register. */
#define NR_ENERGY_SAMPLES	40
static struct {
	u32 us;
	u32 mj;
} energy_samples[NR_ENERGY_SAMPLES];
static unsigned int nr_energy_samples;

static void energy_sample(void)
{
	u64 e;

	if (nr_energy_samples >= NR_ENERGY_SAMPLES || rdmsrq_safe(MSR_PKG_ENERGY_STATUS, &e))
		return;
	energy_samples[nr_energy_samples].us = ktime_us_delta(ktime_get(), exit_time);
	energy_samples[nr_energy_samples].mj = (((e - energy_at_exit) & 0xffffffff) * 1000) >> energy_shift;
	nr_energy_samples++;
}

static void energy_samples_print(void)
{
	char buf[400];
	unsigned int i, len = 0;

	for (i = 0; i < nr_energy_samples; i++) {
		len += scnprintf(buf + len, sizeof(buf) - len, " %u:%u",
				 energy_samples[i].us, energy_samples[i].mj);
		if (len > sizeof(buf) - 32 || i == nr_energy_samples - 1) {
			pr_info("energy after exit (us:mJ)%s\n", buf);
			len = 0;
		}
	}
}
static void lnl_pl1_pulse_work(struct work_struct *work);
static DECLARE_WORK(pulse_work, lnl_pl1_pulse_work);

static u64 with_window(u64 reg, u64 window_from)
{
	return (reg & ~PL1_TIME_WINDOW) | (window_from & PL1_TIME_WINDOW);
}

/* Put back only the window bits, so a concurrent PL1 change is not lost. */
static void pl1_window_put_back(void)
{
	u64 cur;

	if (mmio_pulsed)
		writeq(with_window(readq(mmio_reg), mmio_saved), mmio_reg);

	if (msr_pulsed && !rdmsrq_safe(MSR_PKG_POWER_LIMIT, &cur))
		wrmsrq_safe(MSR_PKG_POWER_LIMIT, with_window(cur, msr_saved));
}

static u64 pulse_bits(void)
{
	return FIELD_PREP(PL1_TIME_WINDOW, pulse_raw & 0x7f);
}

static void msr_pulse(void)
{
	if (!use_msr || msr_pulsed || rdmsrq_safe(MSR_PKG_POWER_LIMIT, &msr_saved))
		return;
	if (!(msr_saved & PL1_ENABLE) || (msr_saved & MSR_PL_LOCK))
		return;
	if (!wrmsrq_safe(MSR_PKG_POWER_LIMIT, with_window(msr_saved, pulse_bits())))
		msr_pulsed = true;
}

/* Runs alongside device resume: MMIO pulse once reachable, hold, put back. */
static void lnl_pl1_pulse_work(struct work_struct *work)
{
	unsigned long deadline = jiffies + 2 * HZ;
	u64 val = ~0ULL;

	last_mmio_delay_us = 0;
	nr_energy_samples = 0;
	for (;;) {
		energy_sample();
		if (!use_mmio || !mmio_reg)
			break;
		val = readq(mmio_reg);
		if (val != ~0ULL || time_after(jiffies, deadline))
			break;
		usleep_range(1000, 1500);
	}

	if (val != ~0ULL && (val & PL1_ENABLE) && !(val & MMIO_PL1_LOCK)) {
		mmio_saved = val;
		writeq(with_window(val, pulse_bits()), mmio_reg);
		mmio_pulsed = true;
		last_mmio_delay_us = ktime_us_delta(ktime_get(), exit_time);
	}
	msr_pulse();

	if (mmio_pulsed || msr_pulsed) {
		msleep(hold_ms);
		pl1_window_put_back();
		pulses++;
	}
	energy_sample();
	energy_samples_print();
	pr_info("s2idle energy %u mJ; PL1 window pulsed %u ms (mmio %s %#llx after %u us, msr %s %#llx)\n",
		last_sleep_energy_mj, hold_ms,
		mmio_pulsed ? "was" : "skipped", val, last_mmio_delay_us,
		msr_pulsed ? "was" : "skipped", msr_saved);
}

/* Called from acpi_s2idle_prepare_late(), just before the s2idle loop. */
static void lnl_pl1_s2idle_prepare(void)
{
	if (rdmsrq_safe(MSR_PKG_ENERGY_STATUS, &energy_before))
		energy_before = 0;
}

/* Called from acpi_s2idle_restore_early(), before devices are resumed. */
static void lnl_pl1_s2idle_restore(void)
{
	u64 energy, unit;

	exit_time = ktime_get();
	mmio_pulsed = false;
	msr_pulsed = false;

	if (!rdmsrq_safe(MSR_PKG_ENERGY_STATUS, &energy) &&
	    !rdmsrq_safe(MSR_RAPL_POWER_UNIT, &unit)) {
		energy_at_exit = energy;
		energy_shift = (unit >> 8) & 0x1f;
		last_sleep_energy_mj = (((energy - energy_before) & 0xffffffff) * 1000) >>
				       energy_shift;
	}

	if (!enable)
		return;

	if (msr_early)
		msr_pulse();

	queue_work(system_unbound_wq, &pulse_work);
}

static struct acpi_s2idle_dev_ops lnl_pl1_s2idle_ops = {
	.prepare = lnl_pl1_s2idle_prepare,
	.restore = lnl_pl1_s2idle_restore,
};

/* Make sure nothing raced with the pulse and left the short window behind. */
static int lnl_pl1_pm_notify(struct notifier_block *nb, unsigned long action, void *unused)
{
	bool bad = false;
	u64 cur;

	if (action != PM_POST_SUSPEND)
		return NOTIFY_OK;

	flush_work(&pulse_work);

	if (mmio_pulsed && ((readq(mmio_reg) ^ mmio_saved) & PL1_TIME_WINDOW))
		bad = true;
	if (msr_pulsed && !rdmsrq_safe(MSR_PKG_POWER_LIMIT, &cur) &&
	    ((cur ^ msr_saved) & PL1_TIME_WINDOW))
		bad = true;

	if (bad) {
		pl1_window_put_back();
		fixups++;
		pr_warn("PL1 window differed after resume, restored it\n");
	}
	mmio_pulsed = false;
	msr_pulsed = false;

	return NOTIFY_OK;
}

static struct notifier_block lnl_pl1_pm_nb = {
	.notifier_call = lnl_pl1_pm_notify,
};

static const struct x86_cpu_id lnl_pl1_cpu_ids[] = {
	X86_MATCH_VFM(INTEL_LUNARLAKE_M, NULL),
	{}
};

static int __init lnl_pl1_init(void)
{
	int ret;

	if (!force && !x86_match_cpu(lnl_pl1_cpu_ids))
		return -ENODEV;

	thermal_pdev = pci_get_device(PCI_VENDOR_ID_INTEL, LNL_THERMAL_DID, NULL);
	if (thermal_pdev && pci_resource_len(thermal_pdev, 0) >= MCHBAR_PKG_POWER_LIMIT + 8)
		mmio_reg = ioremap(pci_resource_start(thermal_pdev, 0) + MCHBAR_PKG_POWER_LIMIT, 8);
	if (!mmio_reg)
		pr_info("no MMIO power-limit register, using the MSR only\n");

	ret = register_pm_notifier(&lnl_pl1_pm_nb);
	if (ret)
		goto err_unmap;

	ret = acpi_register_lps0_dev(&lnl_pl1_s2idle_ops);
	if (ret) {
		pr_err("no LPS0 device, s2idle hook unavailable (%d)\n", ret);
		goto err_notifier;
	}

	pr_info("loaded (mmio %s, pulse_raw %u, hold %u ms)\n",
		mmio_reg ? "mapped" : "absent", pulse_raw, hold_ms);
	return 0;

err_notifier:
	unregister_pm_notifier(&lnl_pl1_pm_nb);
err_unmap:
	if (mmio_reg)
		iounmap(mmio_reg);
	pci_dev_put(thermal_pdev);
	return ret;
}

static void __exit lnl_pl1_exit(void)
{
	acpi_unregister_lps0_dev(&lnl_pl1_s2idle_ops);
	unregister_pm_notifier(&lnl_pl1_pm_nb);
	flush_work(&pulse_work);
	if (mmio_reg)
		iounmap(mmio_reg);
	pci_dev_put(thermal_pdev);
}

module_init(lnl_pl1_init);
module_exit(lnl_pl1_exit);

MODULE_DESCRIPTION("Lunar Lake: drain the PL1 running average after s2idle (prototype)");
MODULE_LICENSE("GPL");
