#include <common.h>
#include <fdt_support.h>
#include <log.h>
#include <irq.h>
#include <dm.h>
#include <dm/lists.h>
#include <dm/pinctrl.h>
#include <power-domain.h>
#include <power/regulator.h>
#include <asm/sbi.h>
#include <power/battery.h>
#include <asm/csr.h>
#include <asm/io.h>
#include <led.h>
#include <asm-generic/gpio.h>
#include <net.h>
#include <miiphy.h>
#include <power/charger.h>
#include <power/spacemit/spacemit_pmic.h>
#include <linux/delay.h>

#define MAX_REGULATOR_COUNT		(3)

#define WAKEUP_SOURCE_POWER_KEY_EVENT	(0x0)
#define WAKEUP_SOURCE_POWER_KEY_INTER	(0x1)
#define SYS_REBOOT			(0x2)

#define PLIC_PMIC_PRIO_REG		0xe0000100
#define PLIC_PMIC_THRESH_REG		0xe0201000
#define PLIC_PMIC_EN_REG		0xe0002088
#define PLIC_PMIC_PENDING_REG		0xe0001008

#define PLIC_PINCTRL_THRESH_REG		0xe0201000
#define PLIC_PINCTRL_PRIO_REG		0xe00000f0
#define PLIC_PINCTRL_EN_REG		0xe0002084
#define PLIC_PINCTRL_PENDING_REG	0xe0001004

#define SBI_HSM_SUSP_TOP_BIT		0x92000000

/* ===== Data Structures ===== */
struct pt_regs {
	unsigned long long sepc;
	unsigned long long ra;
	unsigned long long sp;
	unsigned long long gp;
	unsigned long long tp;
	unsigned long long t0;
	unsigned long long t1;
	unsigned long long t2;
	unsigned long long s0;
	unsigned long long s1;
	unsigned long long a0;
	unsigned long long a1;
	unsigned long long a2;
	unsigned long long a3;
	unsigned long long a4;
	unsigned long long a5;
	unsigned long long a6;
	unsigned long long a7;
	unsigned long long s2;
	unsigned long long s3;
	unsigned long long s4;
	unsigned long long s5;
	unsigned long long s6;
	unsigned long long s7;
	unsigned long long s8;
	unsigned long long s9;
	unsigned long long s10;
	unsigned long long s11;
	unsigned long long t3;
	unsigned long long t4;
	unsigned long long t5;
	unsigned long long t6;
	/* Supervisor */
	unsigned long long sstatus;
	unsigned long long sbadaddr;
	unsigned long long scause;
};

struct suspend_context {
	/* Saved and restored by low-level functions */
	struct pt_regs regs;
	/* Saved and restored by high-level functions */
	unsigned long scratch;
	unsigned long tvec;
	unsigned long ie;
} __aligned(64);

struct gmac_wakeup {
	/* Wakeup source regulators */
	struct udevice *wkup_set[MAX_REGULATOR_COUNT];
	const char **wkup_name;
	/* Power domain */
	struct power_domain pm_domain;
};

extern int __cpu_suspend_enter(void *context);
extern int __cpu_resume_enter(void *context);
extern void flush_dcache_range(unsigned long start, unsigned long end);

/* Global suspend context */
static struct suspend_context context = { 0 };

/* ---------------------------------------------------------------------- */
/*                      Suspend/Resume Helpers                            */
/* ---------------------------------------------------------------------- */
static int sbi_suspend_finisher(unsigned long suspend_type,
								unsigned long resume_addr,
								unsigned long opaque)
{
	struct sbiret ret;

	flush_dcache_range((unsigned long)&context,
						(unsigned long)(&context) + sizeof(struct suspend_context));

	ret = sbi_ecall(SBI_EXT_HSM, SBI_EXT_HSM_HART_SUSPEND,
					suspend_type, resume_addr, opaque, 0, 0, 0);

	return (ret.error) ? ret.error : 0;
}

static void suspend_save_csrs(struct suspend_context *context)
{
	context->scratch = csr_read(CSR_SSCRATCH);
	context->tvec    = csr_read(CSR_STVEC);
	context->ie      = csr_read(CSR_SIE);
}

static void suspend_restore_csrs(struct suspend_context *context)
{
	csr_write(CSR_SSCRATCH, context->scratch);
	csr_write(CSR_STVEC,    context->tvec);
	csr_write(CSR_SIE,      context->ie);
}

static int cpu_suspend(unsigned long arg,
                int (*finish)(unsigned long arg, unsigned long entry, unsigned long context))
{
	int rc = 0;

	if (!finish) {
		return -EINVAL;
	}

	suspend_save_csrs(&context);

	if (__cpu_suspend_enter(&context)) {
		rc = finish(arg,
					(unsigned long)__cpu_resume_enter,
					(unsigned long)&context);
		if (!rc) {
			rc = -EOPNOTSUPP;
		}
	}

	suspend_restore_csrs(&context);

	return rc;
}

static int init_wkup_regulators(struct udevice *dev, struct gmac_wakeup *priv)
{
	int ret = dev_read_string_list(dev, "wk-name", &priv->wkup_name);
	if (ret < 0) {
		printf("%s:%d, failed to read wk source names\n", __func__, __LINE__);
		return ret;
	}

	int count = dev_read_string_count(dev, "wk-name");
	for (int i = 0; i < count; ++i) {
		ret = uclass_get_device_by_phandle(UCLASS_REGULATOR,
						   dev,
						   priv->wkup_name[i],
						   &priv->wkup_set[i]);
		if (ret) {
			printf("%s:%d, failed to get regulator: %s\n",
					__func__, __LINE__, priv->wkup_name[i]);
			return ret;
		}
	}
	return 0;
}

static int enable_eth_phy_wol(void)
{
	struct udevice *dev;
	const struct eth_ops *eth;

	eth_initialize();

	uclass_first_device_check(UCLASS_ETH, &dev);
	if (!dev) {
		pr_err("No ethernet found.\n");
		return -1;
	}
	pr_debug("Find ethernet %s.\n", dev->name);

	eth = dev_get_driver_ops(dev);
	if (!eth) {
		pr_err("No operation structure found.\n");
		return -1;
	}

	if (NULL != eth->start) {
		pr_info("Initial PHY and enable PHY WOL\n");
		eth->start(dev);
	}

	return 0;
}

/* Initialize power domain */
static int init_power_domain(struct udevice *dev, struct gmac_wakeup *priv)
{
	int ret = power_domain_get(dev, &priv->pm_domain);
	if (ret) {
		printf("%s:%d, failed to get power domain\n", __func__, __LINE__);
	}

	return ret;
}

static int gmac_wakeup_probe(struct udevice *dev)
{
	int ret;
	const char *boot_config;
	unsigned int prio_pmic, thresh_pmic;
	unsigned int prio_pinctrl, thresh_pinctrl;
	int reboot_flag;
	struct gmac_wakeup *priv = dev_get_priv(dev);
	struct udevice *power_led = NULL;

	boot_config = env_get("disable-dc-auto-boot");
	if ((NULL != boot_config))
		goto gmac_wakeup;
	else
		return 0;

gmac_wakeup:
	/* get the power-key handler */
	ret = init_wkup_regulators(dev, priv);
	if (ret)
		return ret;

	ret = init_power_domain(dev, priv);
	if (ret)
		return ret;

	/**
	 * if it's reboot from kernel, return directly
	 */
	reboot_flag = regulator_get_value(priv->wkup_set[SYS_REBOOT]);
	if (0 == strcasecmp(boot_config, "true")) {
		if ((reboot_flag & SPM8821_ALIVE_REGISTER_MSK) == SYS_REBOOT_VALUE) {
			reboot_flag &= ~SPM8821_ALIVE_REGISTER_MSK;
			regulator_set_value_force(priv->wkup_set[SYS_REBOOT], reboot_flag);
			return 0;
		}
	} else if (0 == strcasecmp(boot_config, "false")) {
		if ((reboot_flag & SPM8821_ALIVE_REGISTER_MSK) == SYS_POWEROFF_VALUE) {
			reboot_flag &= ~SPM8821_ALIVE_REGISTER_MSK;
			regulator_set_value_force(priv->wkup_set[SYS_REBOOT], reboot_flag);
		} else
			return 0;
	}

	// close the power led "K5"
	ret = led_get_by_label("K5", &power_led);
	if (ret)
		pr_err("get power_led from dts lable error\n");
	led_set_state(power_led, LEDST_OFF);

	/**
	 * 1. enable the power-key interrupt
	 * 2. enable the gmac wakeup interrupt ?
	 */
	/* Clear power key pending events */
	regulator_set_value_force(priv->wkup_set[WAKEUP_SOURCE_POWER_KEY_EVENT],
								PWRKEY_RISING_EVENT |
								PWRKEY_FAILING_EVENT |
								PWRKEY_LONG_PRESS_EVENT |
								PWRKEY_SHORT_PRESS_EVENT);
	/* enable the wol function */
	enable_eth_phy_wol();

	/* Read and set PLIC priority and threshold */
	prio_pmic   = readl((void __iomem *)PLIC_PMIC_PRIO_REG);
	writel(8, (void __iomem *)PLIC_PMIC_PRIO_REG);
	thresh_pmic = readl((void __iomem *)PLIC_PMIC_THRESH_REG);
	writel(7, (void __iomem *)PLIC_PMIC_THRESH_REG);
	/* pmic's interrupt */
	writel(1, (void __iomem *)PLIC_PMIC_EN_REG);
	/* Clear pending */
	writel(0, (void __iomem *)PLIC_PMIC_PENDING_REG);


	prio_pinctrl   = readl((void __iomem *)PLIC_PINCTRL_PRIO_REG);
	writel(8, (void __iomem *)PLIC_PINCTRL_PRIO_REG);
	thresh_pinctrl = readl((void __iomem *)PLIC_PINCTRL_THRESH_REG);
	writel(7, (void __iomem *)PLIC_PINCTRL_THRESH_REG);
	/* pinctrl's interrupt */
	writel(1 << 28, (void __iomem *)PLIC_PINCTRL_EN_REG);
	/* Clear pending */
	writel(0, (void __iomem *)PLIC_PINCTRL_PENDING_REG);

	/* Enable power key failing event */
	regulator_set_value_force(priv->wkup_set[WAKEUP_SOURCE_POWER_KEY_INTER],
								PWRKEY_FAILING_EVENT);

	/* enable the gmac int handler */
	pinctrl_select_state(dev, "default");

	/* enable pmic wakeup function */
	power_domain_on(&priv->pm_domain);
	/* then enter susped */
	cpu_suspend(SBI_HSM_SUSP_TOP_BIT, sbi_suspend_finisher);
	/* disable pmic wakeup function */
	power_domain_off(&priv->pm_domain);


	/* Disable power key interrupt */
	regulator_set_value_force(priv->wkup_set[WAKEUP_SOURCE_POWER_KEY_INTER], 0);
	/* Clear power key pending */
	regulator_set_value_force(priv->wkup_set[WAKEUP_SOURCE_POWER_KEY_EVENT],
								PWRKEY_RISING_EVENT |
								PWRKEY_FAILING_EVENT |
								PWRKEY_LONG_PRESS_EVENT |
								PWRKEY_SHORT_PRESS_EVENT);
	/* Restore PLIC config */
	writel(0, (void __iomem *)PLIC_PMIC_PENDING_REG);
	writel(thresh_pmic, (void __iomem *)PLIC_PMIC_THRESH_REG);
	writel(prio_pmic,   (void __iomem *)PLIC_PMIC_PRIO_REG);
	writel(0,      (void __iomem *)PLIC_PMIC_EN_REG);


	writel(0, (void __iomem *)PLIC_PINCTRL_PENDING_REG);
	writel(thresh_pinctrl, (void __iomem *)PLIC_PINCTRL_THRESH_REG);
	writel(prio_pinctrl,   (void __iomem *)PLIC_PINCTRL_PRIO_REG);
	writel(0,      (void __iomem *)PLIC_PINCTRL_EN_REG);
	writel(0,      (void __iomem *)PLIC_PINCTRL_EN_REG);

	/* Clear PLIC pending */
	writel(0, (void __iomem *)PLIC_PMIC_PENDING_REG);

	return 0;
}

/* Device match table */
static const struct udevice_id gmac_wakeup_ids[] = {
	{ .compatible = "k1,gmac_wakeup" },
	{ }
};

U_BOOT_DRIVER(gmac_wakeup) = {
	.name       = "gmac-wakeup",
	.of_match   = gmac_wakeup_ids,
	.id         = UCLASS_MISC,
	.probe      = gmac_wakeup_probe,
	.priv_auto  = sizeof(struct gmac_wakeup),
};
