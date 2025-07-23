// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2025 Spacemit, Inc
 */

#include <common.h>
#include <dm.h>
#include <net.h>
#include <miiphy.h>
#include <dm/ofnode.h>
#include <linux/delay.h>
#include <asm/global_data.h>
#include <power/pmic.h>
#include <power/spacemit/spacemit_pmic.h>

DECLARE_GLOBAL_DATA_PTR;

extern enum board_boot_mode get_boot_mode(void);

enum board_poweron_mode get_poweron_mode(void)
{
	int ret;
	struct udevice *dev;
	uint8_t value;

	ret = uclass_get_device_by_driver(UCLASS_PMIC,
			DM_DRIVER_GET(spacemit_pm8xx), &dev);
	if (ret) {
		pr_info("NOT P1\n");
		return POWERON_NORMAL;
	}

	pmic_read(dev, SPM8821_PWR_STS0, &value, 1);
	pr_debug("Read PMIC reg %x value 0x%x\n", SPM8821_PWR_STS0, value);
	if (0 != (value & BIT(1))) {
		value = BIT(1);
		pmic_write(dev, SPM8821_PWR_STS0, &value, 1);
		return POWERON_WAKEUP_INTERRUPT;
	}

	pmic_read(dev, SPM8821_PWRKY_EVENT, &value, 1);
	pr_debug("Read PMIC reg %x value 0x%x\n", SPM8821_PWRKY_EVENT, value);
	if (0 != (value & BIT(0))) {
		return POWERON_KEY_PRESS;
	}

	return POWERON_DC_PLUGIN;
}

bool board_power_off(void)
{
	int ret;
	struct udevice *dev;
	uint8_t value;

	ret = uclass_get_device_by_driver(UCLASS_PMIC,
			DM_DRIVER_GET(spacemit_pm8xx), &dev);
	if (ret) {
		pr_info("NOT P1\n");
		return false;
	}

	pmic_read(dev, SPM8821_PWR_CTRL2, &value, 1);
	value |= BIT(2);
	pmic_write(dev, SPM8821_PWR_CTRL2, &value, 1);
	mdelay(100);
	return true;
}

int enable_eth_phy_wol(void)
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

void boot_mode_flter(void)
{
	int offset;
	ofnode node;

	offset = fdt_path_offset((const void *)gd->arch.firmware_fdt_addr, "/chosen");
	node = offset_to_ofnode(offset);

	// during normal boot mode, if disable auto boot after DC plug-in
	// boot only when press power key or wakeup by other sources
	if ((BOOT_MODE_USB != get_boot_mode())
		&& ofnode_read_bool(node, "disable-dc-auto-boot")
		&& (POWERON_DC_PLUGIN == get_poweron_mode())) {
		// enable eth phy WoL(Wake-on-LAN)
		enable_eth_phy_wol();
		board_power_off();
	}
}
