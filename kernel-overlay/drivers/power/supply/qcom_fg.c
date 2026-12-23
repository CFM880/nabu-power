// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2020, The Linux Foundation. All rights reserved. */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/* SOC */
#define BATT_MONOTONIC_SOC		0x009

/* BATT */
#define PARAM_ADDR_BATT_TEMP		0x150
#define BATT_INFO_JEITA_COLD		0x162
#define BATT_INFO_JEITA_COOL		0x163
#define BATT_INFO_JEITA_WARM		0x164
#define BATT_INFO_JEITA_HOT		0x165
#define PARAM_ADDR_BATT_VOLTAGE		0x1a0
#define PARAM_ADDR_BATT_CURRENT		0x1a2

/* RRADC */
#define ADC_RR_BATT_TEMP_LSB		0x288

/* MEMIF */
#define MEM_INTF_STS(chip)			(chip->ops->memif_base + 0x10)
#define MEM_INTF_CFG(chip)			(chip->ops->memif_base + 0x50)
#define MEM_INTF_CTL(chip)			(chip->ops->memif_base + 0x51)
#define MEM_INTF_IMA_CFG(chip)			(chip->ops->memif_base + 0x52)
#define MEM_INTF_IMA_EXP_STS(chip)		(chip->ops->memif_base + 0x55)
#define MEM_INTF_IMA_HW_STS(chip)		(chip->ops->memif_base + 0x56)
#define MEM_INTF_IMA_ERR_STS(chip)		(chip->ops->memif_base + 0x5f)
#define MEM_INTF_IMA_BYTE_EN(chip)		(chip->ops->memif_base + 0x60)
#define MEM_INTF_ADDR_LSB(chip)			(chip->ops->memif_base + 0x61)
#define MEM_INTF_RD_DATA0(chip)			(chip->ops->memif_base + 0x67)
#define MEM_INTF_WR_DATA0(chip)			(chip->ops->memif_base + 0x63)
#define MEM_IF_DMA_STS(chip)			(chip->ops->memif_base + 0x70)
#define MEM_IF_DMA_CTL(chip)			(chip->ops->memif_base + 0x71)

/* SRAM addresses */
#define TEMP_THRESHOLD			0x454
#define BATT_TEMP			0x550
#define BATT_VOLTAGE_CURRENT		0x5cc

#define BATT_TEMP_LSB_MASK		GENMASK(7, 0)
#define BATT_TEMP_MSB_MASK		GENMASK(2, 0)

#define BATT_TEMP_JEITA_COLD		100
#define BATT_TEMP_JEITA_COOL		50
#define BATT_TEMP_JEITA_WARM		400
#define BATT_TEMP_JEITA_HOT		450

#define MEM_INTF_AVAIL			BIT(0)
#define MEM_INTF_CTL_BURST		BIT(7)
#define MEM_INTF_CTL_WR_EN		BIT(6)
#define RIF_MEM_ACCESS_REQ		BIT(7)

#define MEM_IF_TIMEOUT_MS		5000
#define SRAM_ACCESS_RELEASE_DELAY_MS	500

/*
 * GEN4 (PM8150B) SRAM / battery-profile support.
 *
 * Unlike the pre-Gen3 gauges, the PM8150B does not ship a usable battery
 * model in OTP on the nabu: the hardware SOC algorithm only produces
 * meaningful results after the 416-byte battery profile (the same blob the
 * vendor kernel takes from qcom,fg-profile-data) is written into the gauge
 * SRAM and the algorithm is restarted.  The registers below are shared with
 * the PMI8998 driver but the Gen4 SRAM is addressed in 16-bit words, so the
 * access helpers are a Gen4-specific variant of the interleaved IMA path the
 * vendor driver uses.
 */
#define BATT_SOC_INT_RT_STS		0x010
#define SOC_READY_BIT			BIT(1)
#define BATT_SOC_RESTART		0x048
#define RESTART_GO_BIT			BIT(0)

#define MEM_INTF_IMA_OPR_STS(chip)	(chip->ops->memif_base + 0x54)
#define IACS_RDY_BIT			BIT(1)
#define MEM_INTF_ADDR_MSB(chip)		(chip->ops->memif_base + 0x62)
#define MEM_INTF_WR_DATA1(chip)		(chip->ops->memif_base + 0x64)
#define IACS_SLCT_BIT			BIT(5)

/* Gen4 SRAM uses 16-bit words; the address register takes word addresses. */
#define GEN4_BYTES_PER_WORD		2

/* Battery profile and associated system parameters (word / byte offset). */
#define PROFILE_LEN			416
#define PROFILE_LOAD_WORD		65
#define PROFILE_LOAD_OFFSET		0
#define SYS_CONFIG_WORD			60
#define SYS_CONFIG_OFFSET		0
#define PROFILE_INTEGRITY_WORD		299
#define PROFILE_INTEGRITY_OFFSET	0
#define FIRST_LOG_CURRENT_WORD		471
#define FIRST_LOG_CURRENT_OFFSET	0
#define PROFILE_LOAD_BIT		BIT(0)

/*
 * SRAM words from the vendor's PM8150B **v2** parameter table
 * (pm8150b_v2_sram_params; v1 is only used for PM8150B rev 1.0).  The v1 words
 * (285/449/...) point at entirely different parameters on a v2 chip, which is
 * what made the earlier capacity seed and SOC readouts meaningless.
 */
#define FG4_ACT_BATT_CAP_WORD		287	/* learned capacity, mAh */
#define FG4_BATT_SOC_WORD		455	/* coulomb-counted SOC, 0.01% */
#define FG4_FULL_SOC_WORD		461
#define FG4_CC_SOC_WORD			466
#define FG4_MONOTONIC_SOC_WORD		469
/* ESR measurement pulse threshold, vendor default 47 mA, encoding 1000/15625 */
#define FG4_ESR_PULSE_THRESH_WORD	12
#define FG4_ESR_PULSE_NUMR		1000
#define FG4_ESR_PULSE_DENR		15625
#define FG4_ESR_PULSE_DEFAULT_MA	47
/* KI coefficient current thresholds (vendor fg_gen4_set_ki_coeff_curr()) */
#define FG4_KI_THR_LO_MED_WORD		29
#define FG4_KI_THR_LO_MED_OFFSET	1
#define FG4_KI_THR_MED_HI_WORD		30
#define FG4_KI_THR_MED_HI_OFFSET	0
#define FG4_KI_THR_NUMR			1000
#define FG4_KI_THR_DENR			15625
#define FG4_KI_THR_LO_MED_DEFAULT_MA	500
#define FG4_KI_THR_MED_HI_DEFAULT_MA	1000
#define HLOS_RESTART_BIT		BIT(3)

#define CUTOFF_CURR_WORD		19
#define CUTOFF_VOLT_WORD		20
#define SYS_TERM_CURR_WORD		22
#define KI_COEFF_LOW_DISCHG_WORD	25
#define KI_COEFF_LOW_DISCHG_OFFSET	1
#define KI_COEFF_MED_DISCHG_WORD	26
#define KI_COEFF_MED_DISCHG_OFFSET	0
#define KI_COEFF_HI_DISCHG_WORD		26
#define KI_COEFF_HI_DISCHG_OFFSET	1
#define KI_COEFF_LOW_CHG_WORD		28
#define KI_COEFF_LOW_CHG_OFFSET		0
#define KI_COEFF_MED_CHG_OFFSET		1
#define DELTA_BSOC_THR_WORD		30
#define DELTA_BSOC_THR_OFFSET		1
#define DELTA_MSOC_THR_WORD		32
#define DELTA_MSOC_THR_OFFSET		1
#define VBATT_LOW_WORD			35
#define VBATT_LOW_OFFSET		1

/* Encodings copied from the vendor SRAM parameter table. */
#define FG_CUTOFF_VOLT_NUM		1000000
#define FG_CUTOFF_VOLT_DEN		244141
#define FG_CURRENT_NUM			100000
#define FG_CURRENT_DEN			48828
#define FG_VBATT_LOW_NUM		1000
#define FG_VBATT_LOW_DEN		15625
#define FG_VBATT_LOW_OFFSET		(-2000)
#define FG_KI_COEFF_NUM			1000
#define FG_KI_COEFF_DEN			61035
#define FG_DELTA_SOC_NUM		2048
#define FG_DELTA_SOC_DEN		1000
#define FG_DELTA_SOC_OFFSET		0

/* nabu / K82 sunwoda 8720mAh defaults, matching the vendor FG node. */
#define FG_CUTOFF_VOLT_MV		3400
#define FG_CUTOFF_CURR_MA		200
#define FG_SYS_TERM_CURR_MA		(-500)
#define FG_EMPTY_VOLT_MV		3100
#define FG_KI_COEFF_LOW_CHG		315
#define FG_KI_COEFF_MED_CHG		183
#define FG_KI_COEFF_LOW_DISCHG		367
#define FG_KI_COEFF_MED_DISCHG		62
#define FG_KI_COEFF_HI_DISCHG		0
#define FG_DELTA_SOC_THR		5

struct qcom_fg_chip;

struct qcom_fg_ops {
	int (*get_capacity)(struct qcom_fg_chip *chip, int *);
	int (*get_temperature)(struct qcom_fg_chip *chip, int *);
	int (*get_current)(struct qcom_fg_chip *chip, int *);
	int (*get_voltage)(struct qcom_fg_chip *chip, int *);
	int (*get_temp_threshold)(struct qcom_fg_chip *chip,
			enum power_supply_property psp, int *);
	int (*set_temp_threshold)(struct qcom_fg_chip *chip,
			enum power_supply_property psp, int);

	short memif_base;
};

struct qcom_fg_chip {
	struct device *dev;
	unsigned int base;
	struct regmap *regmap;
	const struct qcom_fg_ops *ops;
	struct notifier_block nb;

	struct power_supply *batt_psy;
	struct power_supply_battery_info *batt_info;
	struct power_supply *chg_psy;
	int status;
	int last_status;	/* to detect the charge-full transition */
	struct delayed_work status_changed_work;

	/*
	 * nabu: coulomb-counted state of charge.  The gauge's own SOC words are
	 * not usable on this PMIC (PM8150B), so integrate the current locally
	 * and use the hardware monotonic SOC as the long-term anchor.  This also
	 * gives charge_now at uAh resolution, which the 1 % capacity lacks.
	 */
	s32 charge_now_uah;
	s64 soc_last_ns;
	int soc_pct;
	struct delayed_work soc_work;

	struct completion sram_access_granted;
	struct completion sram_access_revoked;
	struct workqueue_struct *sram_wq;
	struct delayed_work sram_release_access_work;
	spinlock_t sram_request_lock;
	spinlock_t sram_rw_lock;
	int sram_requests;
};

static int qcom_fg_get_capacity_hw(struct qcom_fg_chip *chip, int *val);
static s32 qcom_fg_design_uah(struct qcom_fg_chip *chip);

/************************
 * IO FUNCTIONS
 * **********************/

/**
 * @brief qcom_fg_read() - Read multiple registers with regmap_bulk_read
 *
 * @param chip Pointer to chip
 * @param val Pointer to read values into
 * @param addr Address to read from
 * @param len Number of registers (bytes) to read
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_read(struct qcom_fg_chip *chip, u8 *val, u16 addr, int len)
{
	if (((chip->base + addr) & 0xff00) == 0)
		return -EINVAL;

	dev_vdbg(chip->dev, "%s: Reading 0x%x bytes from 0x%x", __func__, len, addr);

	return regmap_bulk_read(chip->regmap, chip->base + addr, val, len);
}

/**
 * @brief qcom_fg_write() - Write multiple registers with regmap_bulk_write
 *
 * @param chip Pointer to chip
 * @param val Pointer to write values from
 * @param addr Address to write to
 * @param len Number of registers (bytes) to write
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_write(struct qcom_fg_chip *chip, u8 *val, u16 addr, int len)
{
	bool sec_access = (addr & 0xff) > 0xd0;
	u8 sec_addr_val = 0xa5;
	int ret;

	if (((chip->base + addr) & 0xff00) == 0)
			return -EINVAL;

	dev_vdbg(chip->dev, "%s: Writing 0x%x to 0x%x", __func__, *val, addr);

	if (sec_access) {
		ret = regmap_bulk_write(chip->regmap,
				((chip->base + addr) & 0xff00) | 0xd0,
				&sec_addr_val, 1);
		if (ret)
			return ret;
	}

	return regmap_bulk_write(chip->regmap, chip->base + addr, val, len);
}

/**
 * @brief qcom_fg_masked_write() - like qcom_fg_write but applies
 * a mask first.
 *
 * @param chip Pointer to chip
 * @param val Pointer to write values from
 * @param addr Address to write to
 * @param len Number of registers (bytes) to write
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_masked_write(struct qcom_fg_chip *chip, u16 addr, u8 mask, u8 val)
{
	u8 reg;
	int ret;

	ret = qcom_fg_read(chip, &reg, addr, 1);
	if (ret)
		return ret;

	reg &= ~mask;
	reg |= val & mask;

	return qcom_fg_write(chip, &reg, addr, 1);
}

/************************
 * SRAM FUNCTIONS
 * **********************/

/**
 * @brief qcom_fg_sram_check_access() - Check if SRAM is accessible
 *
 * @param chip Pointer to chip
 * @return bool true if accessible, false otherwise
 */
static bool qcom_fg_sram_check_access(struct qcom_fg_chip *chip)
{
	u8 mem_if_status;
	int ret;

	ret = qcom_fg_read(chip, &mem_if_status,
		MEM_INTF_STS(chip), 1);

	if (ret || !(mem_if_status & MEM_INTF_AVAIL))
		return false;

	ret = qcom_fg_read(chip, &mem_if_status,
		MEM_INTF_CFG(chip), 1);

	if (ret)
		return false;

	return !!(mem_if_status & RIF_MEM_ACCESS_REQ);
}

/**
 * @brief qcom_fg_sram_request_access() - Request access to SRAM and wait for it
 * 
 * @param chip Pointer to chip
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_sram_request_access(struct qcom_fg_chip *chip)
{
	bool sram_accessible;
	int ret;

	spin_lock(&chip->sram_request_lock);

	sram_accessible = qcom_fg_sram_check_access(chip);

	dev_vdbg(chip->dev, "Requesting SRAM access, current state: %d, requests: %d\n",
		sram_accessible, chip->sram_requests);

	if (!sram_accessible && chip->sram_requests == 0) {
		ret = qcom_fg_masked_write(chip, MEM_INTF_CFG(chip),
				RIF_MEM_ACCESS_REQ, RIF_MEM_ACCESS_REQ);
		if (ret) {
			dev_err(chip->dev,
				"Failed to set SRAM access request bit: %d\n", ret);

			spin_unlock(&chip->sram_request_lock);
			return ret;
		}
	}

	chip->sram_requests++;

	spin_unlock(&chip->sram_request_lock);

	/* Wait to get access to SRAM, and try again if interrupted */
	do {
		ret = wait_for_completion_interruptible_timeout(
			&chip->sram_access_granted,
			msecs_to_jiffies(MEM_IF_TIMEOUT_MS));
	} while(ret == -ERESTARTSYS);

	if (ret <= 0) {
		ret = -ETIMEDOUT;

		spin_lock(&chip->sram_request_lock);
		chip->sram_requests--;
		spin_unlock(&chip->sram_request_lock);
	} else {
		ret = 0;

		reinit_completion(&chip->sram_access_revoked);
	}

	return ret;
}

/**
 * @brief qcom_fg_sram_release_access() - Release access to SRAM
 *
 * @param chip Pointer to chip
 * @return int 0 on success, negative errno on error
 */
static void qcom_fg_sram_release_access(struct qcom_fg_chip *chip)
{
	spin_lock(&chip->sram_request_lock);

	chip->sram_requests--;

	if(WARN(chip->sram_requests < 0,
			"sram_requests=%d, cannot be negative! resetting to 0.\n",
			chip->sram_requests))
		chip->sram_requests = 0;

	if(chip->sram_requests == 0)
		/* Schedule access release */
		queue_delayed_work(chip->sram_wq, &chip->sram_release_access_work,
			msecs_to_jiffies(SRAM_ACCESS_RELEASE_DELAY_MS));

	spin_unlock(&chip->sram_request_lock);
}

static void qcom_fg_sram_release_access_worker(struct work_struct *work)
{
	struct qcom_fg_chip *chip;
	bool wait = false;
	int ret;

	chip = container_of(work, struct qcom_fg_chip, sram_release_access_work.work);

	spin_lock(&chip->sram_request_lock);

	/* Request access release if there are still no access requests */
	if(chip->sram_requests == 0) {
		qcom_fg_masked_write(chip, MEM_INTF_CFG(chip), RIF_MEM_ACCESS_REQ, 0);
		wait = true;
	}

	spin_unlock(&chip->sram_request_lock);

	if(!wait)
		return;

	/* Wait for SRAM access to be released, and try again if interrupted */
	do {
		ret = wait_for_completion_interruptible_timeout(
			&chip->sram_access_revoked,
			msecs_to_jiffies(MEM_IF_TIMEOUT_MS));
	} while(ret == -ERESTARTSYS);

	reinit_completion(&chip->sram_access_granted);
}

/**
 * @brief qcom_fg_sram_config_access() - Configure access to SRAM
 *
 * @param chip Pointer to chip
 * @param write 0 for read access, 1 for write access
 * @param burst 1 to access mutliple addresses successively
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_sram_config_access(struct qcom_fg_chip *chip,
		bool write, bool burst)
{
	u8 intf_ctl;
	int ret;

	intf_ctl = (write ? MEM_INTF_CTL_WR_EN : 0)
			| (burst ? MEM_INTF_CTL_BURST : 0);

	ret = qcom_fg_write(chip, &intf_ctl,
			MEM_INTF_CTL(chip), 1);
	if (ret) {
		dev_err(chip->dev, "Failed to configure SRAM access: %d\n", ret);
		return ret;
	}

	return 0;
}

/**
 * @brief qcom_fg_sram_read() - Read data from SRAM
 *
 * @param chip Pointer to chip
 * @param val Pointer to read values into
 * @param addr Address to read from
 * @param len Number of bytes to read
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_sram_read(struct qcom_fg_chip *chip,
		u8 *val, u16 addr, int len, int offset)
{
	u8 *rd_data = val;
	int ret = 0;

	ret = qcom_fg_sram_request_access(chip);
	if (ret) {
		dev_err(chip->dev, "Failed to request SRAM access: %d", ret);
		return ret;
	}

	spin_lock(&chip->sram_rw_lock);

	dev_vdbg(chip->dev,
		"Reading address 0x%x with offset %d of length %d from SRAM",
		addr, len, offset);

	ret = qcom_fg_sram_config_access(chip, 0, (len > 4));
	if (ret) {
		dev_err(chip->dev, "Failed to configure SRAM access: %d", ret);
		goto out;
	}

	while(len > 0) {
		/* Set SRAM address register */
		ret = qcom_fg_write(chip, (u8 *) &addr,
				MEM_INTF_ADDR_LSB(chip), 2);
		if (ret) {
			dev_err(chip->dev, "Failed to set SRAM address: %d", ret);
			goto out;
		}

		ret = qcom_fg_read(chip, rd_data,
				MEM_INTF_RD_DATA0(chip) + offset, len);

		addr += 4;

		if (ret)
			goto out;

		rd_data += 4 - offset;
		len -= 4 - offset;
		offset = 0;
	}
out:
	spin_unlock(&chip->sram_rw_lock);
	qcom_fg_sram_release_access(chip);

	return ret;
}

/**
 * @brief qcom_fg_sram_write() - Write data to SRAM
 *
 * @param chip Pointer to chip
 * @param val Pointer to write values from
 * @param addr Address to write to
 * @param len Number of bytes to write
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_sram_write(struct qcom_fg_chip *chip,
		u8 *val, u16 addr, int len, int offset)
{
	u8 *wr_data = val;
	int ret;

	ret = qcom_fg_sram_request_access(chip);
	if (ret) {
		dev_err(chip->dev, "Failed to request SRAM access: %d", ret);
		return ret;
	}

	spin_lock(&chip->sram_rw_lock);

	dev_vdbg(chip->dev,
		"Wrtiting address 0x%x with offset %d of length %d to SRAM",
		addr, len, offset);

	ret = qcom_fg_sram_config_access(chip, 1, (len > 4));
	if (ret) {
		dev_err(chip->dev, "Failed to configure SRAM access: %d", ret);
		goto out;
	}

	while(len > 0) {
		/* Set SRAM address register */
		ret = qcom_fg_write(chip, (u8 *) &addr,
				MEM_INTF_ADDR_LSB(chip), 2);
		if (ret) {
			dev_err(chip->dev, "Failed to set SRAM address: %d", ret);
			goto out;
		}

		ret = qcom_fg_write(chip, wr_data,
				MEM_INTF_WR_DATA0(chip) + offset, len);

		addr += 4;

		if (ret)
			goto out;

		wr_data += 4 - offset;
		len -= 4 - offset;
		offset = 0;
	}
out:
	spin_unlock(&chip->sram_rw_lock);
	qcom_fg_sram_release_access(chip);

	return ret;
}

/*************************
 * BATTERY STATUS
 * ***********************/

/**
 * @brief qcom_fg_get_capacity() - Get remaining capacity of battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
/*
 * Nabu: dump the fuel gauge SRAM parameter block so the charge counter can be
 * identified on real hardware (the vendor SRAM map is not documented in this
 * tree).  Read-only and only on demand, so it costs nothing when unused.
 */
static ssize_t sram_dump_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	unsigned int addr;
	int len = 0, i;
	u8 v[2];

	len += sysfs_emit_at(buf, len, "addr  value\n");
	for (addr = 0x180; addr <= 0x1fe; addr += 2) {
		if (qcom_fg_read(chip, v, addr, 2))
			continue;
		len += sysfs_emit_at(buf, len, "0x%03x %5u  (0x%02x%02x)\n",
				     addr, (v[0] << 8) | v[1], v[0], v[1]);
	}
	/* the monotonic SOC register itself, for reference */
	for (i = 0; i < 4; i++) {
		if (qcom_fg_read(chip, v, 0x008 + i, 1))
			continue;
		len += sysfs_emit_at(buf, len, "0x%03x %5u\n", 0x008 + i, v[0]);
	}
	return len;
}
static DEVICE_ATTR_RO(sram_dump);

static int qcom_fg_gen4_sram_read(struct qcom_fg_chip *chip, u16 word,
				 u8 offset, u8 *val, int len);
static int qcom_fg_gen4_sram_write(struct qcom_fg_chip *chip, u16 word,
				  u8 offset, const u8 *val, int len);
static int qcom_fg_gen4_restart(struct qcom_fg_chip *chip);

/*
 * Nabu: the SRAM parameters the vendor gauge driver uses for its SOC model.
 * Word/offset pairs taken from the vendor tree (qpnp-fg-gen4.c, PM8150B v1/v2
 * tables), so the values can be compared with what the vendor algorithm sees.
 */
static ssize_t soc_params_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	static const struct { const char *name; u16 word; int len; } p[] = {
		/* v2 words (the vendor default) ... */
		{ "ACT_BATT_CAP_v2", FG4_ACT_BATT_CAP_WORD,    2 },
		{ "BATT_SOC_v2",     FG4_BATT_SOC_WORD,        4 },
		{ "FULL_SOC_v2",     FG4_FULL_SOC_WORD,        2 },
		{ "CC_SOC_v2",       FG4_CC_SOC_WORD,          4 },
		{ "MONOTONIC_v2",    FG4_MONOTONIC_SOC_WORD,   2 },
		/* ... and the v1 words, to tell the two chip revisions apart */
		{ "ACT_BATT_CAP_v1", 285, 2 },
		{ "BATT_SOC_v1",     449, 4 },
		{ "FULL_SOC_v1",     455, 2 },
		{ "MONOTONIC_v1",    463, 2 },
	};
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	int i, j, len = 0;
	u8 v[4];

	/* SPMI PMIC identification: rev4 (0x103) chooses the vendor table,
	 * subtype (0x105) tells which PMIC this is. */
	{
		unsigned int type = 0, subtype = 0, rev2 = 0, rev3 = 0, rev4 = 0;

		regmap_read(chip->regmap, 0x104, &type);
		regmap_read(chip->regmap, 0x105, &subtype);
		regmap_read(chip->regmap, 0x101, &rev2);
		regmap_read(chip->regmap, 0x102, &rev3);
		regmap_read(chip->regmap, 0x103, &rev4);
		len += sysfs_emit_at(buf, len,
				     "PMIC type=%#x subtype=%#x rev2=%#x rev3=%#x rev4=%#x\n",
				     type, subtype, rev2, rev3, rev4);
	}

	for (i = 0; i < ARRAY_SIZE(p); i++) {
		if (qcom_fg_gen4_sram_read(chip, p[i].word, 0, v, p[i].len)) {
			len += sysfs_emit_at(buf, len, "%-13s read failed\n",
					     p[i].name);
			continue;
		}
		len += sysfs_emit_at(buf, len, "%-13s w%-4u", p[i].name,
				     p[i].word);
		for (j = 0; j < p[i].len; j++)
			len += sysfs_emit_at(buf, len, " %02x", v[j]);
		len += sysfs_emit_at(buf, len, "\n");
	}
	return len;
}
static DEVICE_ATTR_RO(soc_params);

/* Nabu: hex dump of the battery profile block as the gauge currently holds it
 * (SRAM word 65, 416 bytes), so it can be compared with the DT blob. */
static ssize_t profile_dump_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	u8 v[PROFILE_LEN];
	int i, len = 0;

	if (qcom_fg_gen4_sram_read(chip, PROFILE_LOAD_WORD, PROFILE_LOAD_OFFSET,
				   v, PROFILE_LEN))
		return sysfs_emit(buf, "read failed\n");

	for (i = 0; i < PROFILE_LEN; i++)
		len += sysfs_emit_at(buf, len, "%02x%s", v[i],
				     (i % 16 == 15) ? "\n" : " ");
	return len;
}
static DEVICE_ATTR_RO(profile_dump);

/*
 * Nabu debug hook: write FULL_SOC (and the vendor's 0xFFFF "full" marker into
 * MONOTONIC) from the current state of charge, i.e. pretend the pack is full
 * now.  Used to test the hypothesis that the stretched high-SOC end of the
 * curve is caused by FULL_SOC still holding its invalid power-on value.
 */
static ssize_t full_soc_mark_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	u8 full[2] = { 0xff, 0xff }, bsoc[2];
	u32 cap = 0;
	int rc, b;

	if (kstrtou32(buf, 0, &cap) || cap > 100)
		return -EINVAL;

	b = cap * 100;			/* 0.01% units */
	bsoc[0] = b & 0xff;
	bsoc[1] = (b >> 8) & 0xff;

	rc = qcom_fg_gen4_sram_write(chip, FG4_FULL_SOC_WORD, 0, bsoc, 2);
	if (rc)
		return rc;
	rc = qcom_fg_gen4_sram_write(chip, FG4_MONOTONIC_SOC_WORD, 0, full, 2);
	if (rc)
		return rc;

	dev_info(chip->dev, "FULL_SOC marked at %u%% (bsoc=%d)\n", cap, b);
	return count;
}
static DEVICE_ATTR_WO(full_soc_mark);

/* Restore the gauge's "invalid" FULL_SOC marker (0xFFFF), i.e. undo a
 * full_soc_mark experiment. */
static ssize_t full_soc_restore_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	u8 inv[2] = { 0xff, 0xff };
	int rc;

	rc = qcom_fg_gen4_sram_write(chip, FG4_FULL_SOC_WORD, 0, inv, 2);
	if (rc)
		return rc;
	rc = qcom_fg_gen4_sram_write(chip, FG4_MONOTONIC_SOC_WORD, 0, inv, 2);
	if (rc)
		return rc;

	dev_info(chip->dev, "FULL_SOC restored to invalid (0xFFFF)\n");
	return count;
}
static DEVICE_ATTR_WO(full_soc_restore);

/* Re-derive the state of charge from the current open-circuit voltage, the way
 * the vendor driver does after loading a profile. */
static ssize_t soc_restart_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	int rc = qcom_fg_gen4_restart(chip);

	if (rc)
		return rc;
	dev_info(chip->dev, "gauge SOC restarted\n");
	return count;
}
static DEVICE_ATTR_WO(soc_restart);

/*
 * nabu: read the gauge's own monotonic SOC next to the software coulomb
 * counter.  The software counter cannot integrate while the AP sleeps, so a
 * standby measurement has to compare this value (or re-learn it from the OCV
 * with soc_restart) across the sleep.
 */
static ssize_t hw_soc_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct qcom_fg_chip *chip = dev_get_drvdata(dev);
	int pct = -1, cur = 0;

	if (qcom_fg_get_capacity_hw(chip, &pct))
		return -EIO;
	if (chip->ops->get_current(chip, &cur))
		cur = 0;

	return sysfs_emit(buf,
			  "hw_soc=%d sw_soc=%d charge_now_uah=%d current_ua=%d\n",
			  pct, chip->soc_pct, chip->charge_now_uah, cur);
}
static DEVICE_ATTR_RO(hw_soc);

static int qcom_fg_get_capacity(struct qcom_fg_chip *chip, int *val)
{
	u8 cap[2];
	int ret;

	/*
	 * Nabu: prefer the coulomb-counted SOC the vendor driver reports
	 * (SRAM BATT_SOC, 0.01%), and only fall back to the monotonic register
	 * below when that read is unavailable or out of range.  The monotonic
	 * value is a smoothing aid - reporting it directly made the charge
	 * advance about 2.3x faster than the charge actually moving.
	 */
	{
		u8 raw[4] = {};
		u32 bsoc;

		ret = qcom_fg_gen4_sram_read(chip, FG4_BATT_SOC_WORD, 0, raw, 4);
		if (!ret) {
			bsoc = (u32)raw[0] | ((u32)raw[1] << 8) |
			       ((u32)raw[2] << 16) | ((u32)raw[3] << 24);
			if (bsoc <= 10000) {
				*val = DIV_ROUND_CLOSEST(bsoc, 100);
				return 0;
			}
		}
	}

	ret = qcom_fg_read(chip, cap, BATT_MONOTONIC_SOC, 2);
	if (ret) {
		dev_err(chip->dev, "Failed to read capacity: %d", ret);
		return ret;
	}

	if (cap[0] != cap[1]) {
		cap[0] = cap[0] < cap[1] ? cap[0] : cap[1];
	}

	/*
	 * 0x00 and 0xff are the fuel gauge's empty/full endpoints. Keep them
	 * out of the 1..99 scaling so a full battery is reported as 100%
	 * instead of being folded down to 99%; everything in between maps to
	 * 1..99. This mirrors the vendor fg_get_msoc() encoding.
	 */
	if (cap[0] == 0xff)
		*val = 100;
	else if (cap[0] == 0)
		*val = 0;
	else
		*val = DIV_ROUND_CLOSEST((cap[0] - 1) * 98, 0xff - 2) + 1;

	return 0;
}

/**
 * @brief qcom_fg_get_temperature() - Get temperature of battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_get_temperature(struct qcom_fg_chip *chip, int *val)
{
	int temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_sram_read(chip, readval, BATT_TEMP, 2, 2);
	if (ret) {
		dev_err(chip->dev, "Failed to read temperature: %d", ret);
		return ret;
	}

	temp = readval[1] << 8 | readval[0];
	*val = temp * 625 / 1000 - 2730;
	return 0;
}

/**
 * @brief qcom_fg_get_current() - Get current being drawn from battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_get_current(struct qcom_fg_chip *chip, int *val)
{
	s16 temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_sram_read(chip, readval, BATT_VOLTAGE_CURRENT, 2, 3);
	if (ret) {
		dev_err(chip->dev, "Failed to read current: %d", ret);
		return ret;
	}

	temp = (s16)(readval[1] << 8 | readval[0]);
	*val = div_s64((s64)temp * 152587, 1000);

	return 0;
}

/**
 * @brief qcom_fg_get_voltage() - Get voltage of battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_get_voltage(struct qcom_fg_chip *chip, int *val)
{
	int temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_sram_read(chip, readval, BATT_VOLTAGE_CURRENT, 2, 1);
	if (ret) {
		dev_err(chip->dev, "Failed to read voltage: %d", ret);
		return ret;
	}

	temp = readval[1] << 8 | readval[0];
	*val = div_u64((u64)temp * 152587, 1000);

	return 0;
}

/**
 * @brief qcom_fg_get_temp_threshold() - Get configured temperature thresholds
 *
 * @param chip Pointer to chip
 * @param psp Power supply property of temperature limit
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_get_temp_threshold(struct qcom_fg_chip *chip,
				enum power_supply_property psp, int *val)
{
	u8 temp;
	int offset;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_TEMP_MIN:
		offset = 0;
		break;
	case POWER_SUPPLY_PROP_TEMP_MAX:
		offset = 1;
		break;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
		offset = 2;
		break;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MAX:
		offset = 3;
		break;
	default:
		return -EINVAL;
	}

	ret = qcom_fg_sram_read(chip, &temp, TEMP_THRESHOLD, 1, offset);
	if (ret < 0) {
		dev_err(chip->dev, "Failed to read JEITA property %d level: %d\n", psp, ret);
		return ret;
	}

	*val = (temp - 30) * 10;

	return 0;
}

/**
 * @brief qcom_fg_set_temp_threshold() - Configure temperature thresholds
 *
 * @param chip Pointer to chip
 * @param psp Power supply property of temperature limit
 * @param val Pointer to get value from
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_set_temp_threshold(struct qcom_fg_chip *chip,
				enum power_supply_property psp, int val)
{
	u8 temp;
	int offset;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_TEMP_MIN:
		offset = 0;
		break;
	case POWER_SUPPLY_PROP_TEMP_MAX:
		offset = 1;
		break;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
		offset = 2;
		break;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MAX:
		offset = 3;
		break;
	default:
		return -EINVAL;
	}

	temp = val / 10 + 30;

	ret = qcom_fg_sram_write(chip, &temp, TEMP_THRESHOLD, 1, offset);
	if (ret < 0) {
		dev_err(chip->dev, "Failed to write JEITA property %d level: %d\n", psp, ret);
		return ret;
	}

	return 0;
}

/*************************
 * BATTERY STATUS, GEN3
 * ***********************/

/**
 * @brief qcom_fg_gen3_get_temperature() - Get temperature of battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_gen3_get_temperature(struct qcom_fg_chip *chip, int *val)
{
	int temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_read(chip, readval, PARAM_ADDR_BATT_TEMP, 2);
	if (ret) {
		dev_err(chip->dev, "Failed to read temperature: %d\n", ret);
		return ret;
	}

	temp = ((readval[1] & BATT_TEMP_MSB_MASK) << 8) |
		(readval[0] & BATT_TEMP_LSB_MASK);
	temp = DIV_ROUND_CLOSEST(temp * 10, 4);

	*val = temp -2730;
	return 0;
}

/**
 * @brief qcom_fg_gen3_get_current() - Get current being drawn from battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_gen3_get_current(struct qcom_fg_chip *chip, int *val)
{
	s16 temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_read(chip, readval, PARAM_ADDR_BATT_CURRENT, 2);
	if (ret) {
		dev_err(chip->dev, "Failed to read current: %d\n", ret);
		return ret;
	}

	//handle rev 1 too
	temp = (s16)(readval[1] << 8 | readval[0]);
	*val = div_s64((s64)temp * 488281, 1000);

	return 0;
}

/**
 * @brief qcom_fg_gen3_get_voltage() - Get voltage of battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_gen3_get_voltage(struct qcom_fg_chip *chip, int *val)
{
	int temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_read(chip, readval, PARAM_ADDR_BATT_VOLTAGE, 2);
	if (ret) {
		dev_err(chip->dev, "Failed to read voltage: %d\n", ret);
		return ret;
	}

	//handle rev 1 too
	temp = readval[1] << 8 | readval[0];
	*val = div_u64((u64)temp * 122070, 1000);
	return 0;
}

/**
 * @brief qcom_fg_gen3_get_temp_threshold() - Get configured temperature thresholds
 *
 * @param chip Pointer to chip
 * @param psp Power supply property of temperature limit
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_gen3_get_temp_threshold(struct qcom_fg_chip *chip,
				enum power_supply_property psp, int *val)
{
	u8 temp;
	u16 reg;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_TEMP_MIN:
		reg = BATT_INFO_JEITA_COLD;
		break;
	case POWER_SUPPLY_PROP_TEMP_MAX:
		reg = BATT_INFO_JEITA_HOT;
		break;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
		reg = BATT_INFO_JEITA_COOL;
		break;
	case POWER_SUPPLY_PROP_TEMP_ALERT_MAX:
		reg = BATT_INFO_JEITA_WARM;
		break;
	default:
		return -EINVAL;
	}

	ret = qcom_fg_read(chip, &temp, reg, 1);
	if (ret < 0) {
		dev_err(chip->dev, "Failed to read JEITA property %d level: %d\n", psp, ret);
		return ret;
	}

	/* Resolution is 0.5C. Base is -30C. */
	*val = (((5 * temp) / 10) - 30) * 10;
	return 0;
}

/*************************
 * BATTERY STATUS, GEN4
 * ***********************/

/**
 * @brief qcom_fg_gen4_get_temperature() - Get temperature of battery
 *
 * @param chip Pointer to chip
 * @param val Pointer to store value at
 * @return int 0 on success, negative errno on error
 */
static int qcom_fg_gen4_get_temperature(struct qcom_fg_chip *chip, int *val)
{
	int temp;
	u8 readval[2];
	int ret;

	ret = qcom_fg_read(chip, readval, ADC_RR_BATT_TEMP_LSB, 2);
	if (ret) {
		dev_err(chip->dev, "Failed to read temperature: %d", ret);
		return ret;
	}

	temp = readval[1] << 8 | readval[0];
	*val = temp * 10;
	return 0;
}

/************************
 * BATTERY POWER SUPPLY
 * **********************/

/* Pre-Gen3 fuel gauge. PMI8996 and older */
static const struct qcom_fg_ops ops_fg = {
	.get_capacity = qcom_fg_get_capacity,
	.get_temperature = qcom_fg_get_temperature,
	.get_current = qcom_fg_get_current,
	.get_voltage = qcom_fg_get_voltage,
	.get_temp_threshold = qcom_fg_get_temp_threshold,
	.set_temp_threshold = qcom_fg_set_temp_threshold,
	.memif_base = 0x400,
};

/* Gen3 fuel gauge. PMI8998 and newer */
static const struct qcom_fg_ops ops_fg_gen3 = {
	.get_capacity = qcom_fg_get_capacity,
	.get_temperature = qcom_fg_gen3_get_temperature,
	.get_current = qcom_fg_gen3_get_current,
	.get_voltage = qcom_fg_gen3_get_voltage,
	.get_temp_threshold = qcom_fg_gen3_get_temp_threshold,
	.memif_base = 0x400,
};

/* Gen4 fuel gauge. PM8150B and newer */
static const struct qcom_fg_ops ops_fg_gen4 = {
	.get_capacity = qcom_fg_get_capacity,
	.get_temperature = qcom_fg_gen4_get_temperature,
	.get_current = qcom_fg_gen3_get_current,
	.get_voltage = qcom_fg_gen3_get_voltage,
	.get_temp_threshold = qcom_fg_gen3_get_temp_threshold,
	.memif_base = 0x300,
};

static enum power_supply_property qcom_fg_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
	POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TEMP_MIN,
	POWER_SUPPLY_PROP_TEMP_MAX,
	POWER_SUPPLY_PROP_TEMP_ALERT_MIN,
	POWER_SUPPLY_PROP_TEMP_ALERT_MAX,
};

static int qcom_fg_get_property(struct power_supply *psy,
		enum power_supply_property psp,
		union power_supply_propval *val)
{
	struct qcom_fg_chip *chip = power_supply_get_drvdata(psy);
	int temp, ret = 0;

	dev_dbg(chip->dev, "Getting property: %d", psp);

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		/* Get status from charger if available */
		if (chip->chg_psy &&
			chip->status != POWER_SUPPLY_STATUS_UNKNOWN) {
			val->intval = chip->status;
			break;
		} else {
			/*
			 * Fall back to capacity and current-based
			 * status checking
			 */
			ret = chip->ops->get_capacity(chip, &temp);
			if (ret) {
				val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
				break;
			}
			if (temp == 100) {
				val->intval = POWER_SUPPLY_STATUS_FULL;
				break;
			}

			ret = chip->ops->get_current(chip, &temp);
			if (ret) {
				val->intval = POWER_SUPPLY_STATUS_UNKNOWN;
				break;
			}
			if (temp < 0)
				val->intval = POWER_SUPPLY_STATUS_CHARGING;
			else if (temp > 0)
				val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			else
				val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}

		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		/*
		 * The SMB5 reports the end of the CC/CV top-off through the
		 * charger status. Surface that as 100% so the battery does not
		 * appear stuck at the gauge's 99% ceiling while it is full.
		 */
		if (chip->chg_psy &&
		    chip->status == POWER_SUPPLY_STATUS_FULL)
			val->intval = 100;
		else if (chip->soc_pct >= 0)
			val->intval = chip->soc_pct;
		else
			ret = qcom_fg_get_capacity_hw(chip, &val->intval);
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = chip->ops->get_current(chip, &val->intval);
		/*
		 * The fuel gauge reports negative current while charging
		 * (Qualcomm convention), but the power_supply ABI and UPower
		 * expect positive to mean charging. Flip the sign so desktop
		 * consumers report the charging state correctly.
		 */
		if (!ret)
			val->intval = -val->intval;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = chip->ops->get_voltage(chip, &val->intval);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN:
		val->intval = chip->batt_info->voltage_min_design_uv;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN:
		val->intval = chip->batt_info->voltage_max_design_uv;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = chip->batt_info->charge_full_design_uah;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		val->intval = chip->charge_now_uah;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = qcom_fg_design_uah(chip);
		break;
	case POWER_SUPPLY_PROP_ENERGY_NOW:
		/*
		 * Use the same nominal voltage as ENERGY_FULL, otherwise a full
		 * pack at 4.4 V reports more energy than ENERGY_FULL.
		 */
		val->intval = (s64)chip->charge_now_uah * 3850000 / 1000000;
		break;
	case POWER_SUPPLY_PROP_ENERGY_FULL:
		val->intval = (s64)qcom_fg_design_uah(chip) * 3850000 / 1000000;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		ret = chip->ops->get_temperature(chip, &val->intval);
		break;
	case POWER_SUPPLY_PROP_TEMP_MIN:
	case POWER_SUPPLY_PROP_TEMP_MAX:
	case POWER_SUPPLY_PROP_TEMP_ALERT_MIN:
	case POWER_SUPPLY_PROP_TEMP_ALERT_MAX:
		ret = chip->ops->get_temp_threshold(chip, psp, &val->intval);
		break;
	default:
		dev_err(chip->dev, "invalid property: %d\n", psp);
		return -EINVAL;
	}

	return ret;
}

static const struct power_supply_desc batt_psy_desc = {
	.name = "qcom-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = qcom_fg_props,
	.num_properties = ARRAY_SIZE(qcom_fg_props),
	.get_property = qcom_fg_get_property,
};

/********************
 * INIT FUNCTIONS
 * ******************/

static int qcom_fg_iacs_clear_sequence(struct qcom_fg_chip *chip)
{
	u8 temp;
	int data_off, ret;

	/* clear the error */
	ret = qcom_fg_masked_write(chip, MEM_INTF_IMA_CFG(chip), BIT(2), BIT(2));
	if (ret) {
		dev_err(chip->dev, "Failed to write IMA_CFG: %d\n", ret);
		return ret;
	}

	temp = 0x4;
	ret = qcom_fg_write(chip, &temp, MEM_INTF_ADDR_LSB(chip) + 1, 1);
	if (ret) {
		dev_err(chip->dev, "Failed to write MEM_INTF_ADDR_MSB: %d\n", ret);
		return ret;
	}

	/*
	 * Gen4 (PM8150B) addresses SRAM in 16-bit words, so the second
	 * data register is WR/RD_DATA1; older gauges use DATA3.
	 */
	data_off = (chip->ops == &ops_fg_gen4) ? 1 : 3;

	temp = 0x0;
	ret = qcom_fg_write(chip, &temp, MEM_INTF_WR_DATA0(chip) + data_off, 1);
	if (ret) {
		dev_err(chip->dev, "Failed to write WR_DATA: %d\n", ret);
		return ret;
	}

	ret = qcom_fg_read(chip, &temp, MEM_INTF_RD_DATA0(chip) + data_off, 1);
	if (ret) {
		dev_err(chip->dev, "Failed to read RD_DATA: %d\n", ret);
		return ret;
	}

	ret = qcom_fg_masked_write(chip, MEM_INTF_IMA_CFG(chip), BIT(2), 0);
	if (ret) {
		dev_err(chip->dev, "Failed to write IMA_CFG: %d\n", ret);
		return ret;
	}

	return 0;
}

static int qcom_fg_clear_ima(struct qcom_fg_chip *chip,
		bool check_hw_sts)
{
	u8 err_sts, exp_sts, hw_sts;
	bool run_err_clr_seq = false;
	int ret;

	ret = qcom_fg_read(chip, &err_sts,
			MEM_INTF_IMA_ERR_STS(chip), 1);
	if (ret) {
		dev_err(chip->dev, "Failed to read IMA_ERR_STS: %d\n", ret);
		return ret;
	}

	ret = qcom_fg_read(chip, &exp_sts,
			MEM_INTF_IMA_EXP_STS(chip), 1);
	if (ret) {
		dev_err(chip->dev, "Failed to read IMA_EXP_STS: %d\n", ret);
		return ret;
	}

	if (check_hw_sts) {
		ret = qcom_fg_read(chip, &hw_sts,
				MEM_INTF_IMA_HW_STS(chip), 1);
		if (ret) {
			dev_err(chip->dev, "Failed to read IMA_HW_STS: %d\n", ret);
			return ret;
		}
		/*
		 * Lower nibble should be equal to upper nibble before SRAM
		 * transactions begins from SW side.
		 */
		if ((hw_sts & 0x0f) != hw_sts >> 4) {
			dev_dbg(chip->dev, "IMA HW not in correct state, hw_sts=%x\n",
					hw_sts);
			run_err_clr_seq = true;
		}
	}

	if (exp_sts & (BIT(0) | BIT(1) | BIT(3) |
		BIT(4) | BIT(5) | BIT(6) |
		BIT(7))) {
		dev_dbg(chip->dev, "IMA exception bit set, exp_sts=%x\n", exp_sts);
		run_err_clr_seq = true;
	}

	if (run_err_clr_seq) {
		ret = qcom_fg_iacs_clear_sequence(chip);
		if (!ret)
			return -EAGAIN;
	}

	return 0;
}

static irqreturn_t qcom_fg_handle_soc_delta(int irq, void *data)
{
	struct qcom_fg_chip *chip = data;

	/* Signal change in state of charge */
	power_supply_changed(chip->batt_psy);
	dev_dbg(chip->dev, "SOC changed");

	return IRQ_HANDLED;
}

static irqreturn_t qcom_fg_handle_mem_avail(int irq, void *data)
{
	struct qcom_fg_chip *chip = data;

	if (qcom_fg_sram_check_access(chip)) {
		complete_all(&chip->sram_access_granted);
		dev_dbg(chip->dev, "SRAM access granted");
	} else {
		complete_all(&chip->sram_access_revoked);
		dev_dbg(chip->dev, "SRAM access revoked");
	}

	return IRQ_HANDLED;
}

static void qcom_fg_status_changed_worker(struct work_struct *work)
{
	struct qcom_fg_chip *chip = container_of(work, struct qcom_fg_chip,
						status_changed_work.work);

	power_supply_changed(chip->batt_psy);
}

/*
 * Nabu: tell the gauge where "full" is, the way the vendor's
 * fg_gen4_configure_full_soc() does once the mask clears: FULL_SOC gets the
 * current coulomb-counted SOC (0.01%) and MONOTONIC gets the 0xFFFF marker.
 * Without it FULL_SOC keeps its power-on value (0xFFFF, i.e. "no full point"),
 * which distorts the top of the voltage-to-SOC curve - the region where our
 * reported charge was measured running fastest.
 */
static void qcom_fg_mark_full(struct qcom_fg_chip *chip)
{
	u8 full[2] = { 0xff, 0xff }, bsoc[2];
	unsigned int cap = 0;
	int b, ret;

	if (chip->ops->get_capacity &&
	    chip->ops->get_capacity(chip, (int *)&cap))
		return;

	b = DIV_ROUND_CLOSEST(cap * 100, 1);	/* to 0.01% */
	bsoc[0] = b & 0xff;
	bsoc[1] = (b >> 8) & 0xff;

	ret = qcom_fg_gen4_sram_write(chip, FG4_FULL_SOC_WORD, 0, bsoc, 2);
	if (ret)
		return;
	ret = qcom_fg_gen4_sram_write(chip, FG4_MONOTONIC_SOC_WORD, 0, full, 2);
	if (ret)
		return;

	dev_info(chip->dev, "charge full: FULL_SOC marked at %u%% (bsoc=%d)\n",
		 cap, b);
}

static int qcom_fg_notifier_call(struct notifier_block *nb,
		unsigned long val, void *v)
{
	struct qcom_fg_chip *chip = container_of(nb, struct qcom_fg_chip, nb);
	struct power_supply *psy = v;
	union power_supply_propval propval;
	int ret;

	if (psy == chip->chg_psy) {
		ret = power_supply_get_property(psy,
				POWER_SUPPLY_PROP_STATUS, &propval);
		if (ret)
			chip->status = POWER_SUPPLY_STATUS_UNKNOWN;
		else
			chip->status = propval.intval;

		if (chip->status == POWER_SUPPLY_STATUS_FULL &&
		    chip->last_status != POWER_SUPPLY_STATUS_FULL) {
			int hw_soc = -1;

			/*
			 * nabu: only move the full point when the battery really
			 * is nearly full.  A weak input (a PC's 500 mA port, a
			 * charger glitch) can report FULL at an arbitrary SOC,
			 * and the whole curve is then scaled to that point:
			 * measured once at 57 %, after which the battery dropped
			 * 1.7x faster than reality and the reported charge was
			 * still 74 % when the gauge itself was at 49 %.
			 */
			if (!qcom_fg_get_capacity_hw(chip, &hw_soc) &&
			    hw_soc >= 95)
				qcom_fg_mark_full(chip);
			else
				dev_info(chip->dev,
					 "charge full ignored at %d%% (not near full)\n",
					 hw_soc);
		}
		chip->last_status = chip->status;

		power_supply_changed(chip->batt_psy);

		if (chip->status == POWER_SUPPLY_STATUS_UNKNOWN) {
			/*
			 * REVISIT: Find better solution or remove current-based
			 * status checking once checking is properly implemented
			 * in charger drivers

			 * Sometimes it take a while for current to stabilize,
			 * so signal property change again later to make sure
			 * current-based status is properly detected.
			 */
			cancel_delayed_work_sync(&chip->status_changed_work);
			schedule_delayed_work(&chip->status_changed_work,
						msecs_to_jiffies(1000));
		}
	}

	return NOTIFY_OK;
}

/*****************************
 * GEN4 (PM8150B) SOC PROFILE
 * ***************************/

static int qcom_fg_gen4_mem_access(struct qcom_fg_chip *chip, bool enable)
{
	u8 val;
	int ret, i;

	if (!enable)
		return qcom_fg_masked_write(chip, MEM_INTF_CFG(chip),
				RIF_MEM_ACCESS_REQ | IACS_SLCT_BIT, 0);

	/*
	 * Wait for any previous transaction to release the interface and
	 * then request IMA access. The vendor hardware uses an inverting
	 * MEM_ACCESS_REQ bit here.
	 */
	for (i = 0; i < 5; i++) {
		ret = qcom_fg_read(chip, &val, MEM_INTF_CFG(chip), 1);
		if (ret)
			return ret;
		if (!(val & RIF_MEM_ACCESS_REQ))
			break;
		usleep_range(4000, 4100);
	}

	if (val & RIF_MEM_ACCESS_REQ) {
		dev_err(chip->dev, "FG SRAM access not released\n");
		return -EBUSY;
	}

	val = RIF_MEM_ACCESS_REQ | IACS_SLCT_BIT;
	return qcom_fg_write(chip, &val, MEM_INTF_CFG(chip), 1);
}

static int qcom_fg_gen4_iacs_ready(struct qcom_fg_chip *chip)
{
	u8 val;
	int ret, i;

	usleep_range(30, 35);
	for (i = 0; i < 250; i++) {
		ret = qcom_fg_read(chip, &val, MEM_INTF_IMA_OPR_STS(chip), 1);
		if (ret)
			return ret;
		if (val & IACS_RDY_BIT)
			return 0;
		usleep_range(5000, 7000);
	}

	dev_err(chip->dev, "IACS_RDY not set (opr_sts=0x%x)\n", val);
	return -EBUSY;
}

static int qcom_fg_gen4_set_address(struct qcom_fg_chip *chip, u16 word)
{
	u8 buf[2] = { word & 0xff, word >> 8 };

	return qcom_fg_write(chip, buf, MEM_INTF_ADDR_LSB(chip), 2);
}

/*
 * Gen4 SRAM transactions. The address register takes 16-bit word addresses
 * and the data registers hold 16-bit words, matching the vendor driver.
 */
static int qcom_fg_gen4_sram_rw(struct qcom_fg_chip *chip, bool write,
		u16 word, u8 offset, u8 *val, int len)
{
	u8 *ptr = val, num_bytes, byte_en, dummy = 0;
	bool burst = (offset + len) > GEN4_BYTES_PER_WORD;
	int ret, i;

	ret = qcom_fg_gen4_mem_access(chip, true);
	if (ret)
		return ret;

	ret = qcom_fg_sram_config_access(chip, write, burst);
	if (ret) {
		dev_err(chip->dev, "failed to configure SRAM access: %d\n", ret);
		goto release;
	}

	ret = qcom_fg_gen4_iacs_ready(chip);
	if (ret)
		goto release;

	ret = qcom_fg_gen4_set_address(chip, word);
	if (ret)
		goto release;

	ret = qcom_fg_gen4_iacs_ready(chip);
	if (ret)
		goto release;

	while (len > 0) {
		num_bytes = (offset + len) > GEN4_BYTES_PER_WORD ?
			(GEN4_BYTES_PER_WORD - offset) : len;

		if (!write) {
			ret = qcom_fg_read(chip, ptr,
					MEM_INTF_RD_DATA0(chip) + offset,
					num_bytes);
			if (ret)
				goto release;
		} else {
			byte_en = 0;
			for (i = offset; i < offset + num_bytes; i++)
				byte_en |= BIT(i);

			ret = qcom_fg_write(chip, &byte_en,
					MEM_INTF_IMA_BYTE_EN(chip), 1);
			if (ret)
				goto release;

			ret = qcom_fg_write(chip, ptr,
					MEM_INTF_WR_DATA0(chip) + offset,
					num_bytes);
			if (ret)
				goto release;

			/*
			 * The last byte write starts the transaction; poke
			 * WR_DATA1 when it carries no valid data.
			 */
			if (!(byte_en & BIT(1))) {
				ret = qcom_fg_write(chip, &dummy,
						MEM_INTF_WR_DATA1(chip), 1);
				if (ret)
					goto release;
			}
		}

		ret = qcom_fg_clear_ima(chip, false);
		if (ret && ret != -EAGAIN)
			goto release;

		ptr += num_bytes;
		len -= num_bytes;
		offset = 0;
		word++;

		ret = qcom_fg_gen4_iacs_ready(chip);
		if (ret)
			goto release;

		/* Gen4 SRAM needs the next word address explicitly set. */
		if (len > 0) {
			ret = qcom_fg_gen4_set_address(chip, word);
			if (ret)
				goto release;
			ret = qcom_fg_gen4_iacs_ready(chip);
			if (ret)
				goto release;
		}
	}
	ret = 0;

release:
	qcom_fg_gen4_mem_access(chip, false);
	return ret;
}

static int qcom_fg_gen4_sram_write(struct qcom_fg_chip *chip, u16 word,
		u8 offset, const u8 *val, int len)
{
	return qcom_fg_gen4_sram_rw(chip, true, word, offset, (u8 *)val, len);
}

static int qcom_fg_gen4_sram_read(struct qcom_fg_chip *chip, u16 word,
		u8 offset, u8 *val, int len)
{
	return qcom_fg_gen4_sram_rw(chip, false, word, offset, val, len);
}

static int qcom_fg_gen4_sram_masked_write(struct qcom_fg_chip *chip,
		u16 word, u8 offset, u8 mask, u8 val)
{
	u8 reg;
	int ret;

	ret = qcom_fg_gen4_sram_read(chip, word, offset, &reg, 1);
	if (ret)
		return ret;

	reg &= ~mask;
	reg |= val & mask;

	return qcom_fg_gen4_sram_write(chip, word, offset, &reg, 1);
}

/* Encode and store a value using a vendor SRAM parameter scaling. */
static int qcom_fg_gen4_sram_encode(struct qcom_fg_chip *chip, u16 word,
		u8 offset, int val, int num, int den, int vofs, int len)
{
	u8 buf[4] = {};
	s64 tmp;
	int i;

	tmp = div_s64((s64)(val + vofs) * num, den);
	for (i = 0; i < len; i++) {
		buf[i] = tmp & 0xff;
		tmp >>= 8;
	}

	return qcom_fg_gen4_sram_write(chip, word, offset, buf, len);
}

static int qcom_fg_gen4_restart(struct qcom_fg_chip *chip)
{
	u8 val;
	int ret, i;

	ret = qcom_fg_masked_write(chip, BATT_SOC_RESTART, RESTART_GO_BIT,
			RESTART_GO_BIT);
	if (ret)
		return ret;

	for (i = 0; i < 100; i++) {
		ret = qcom_fg_read(chip, &val, BATT_SOC_INT_RT_STS, 1);
		if (ret)
			break;
		if (val & SOC_READY_BIT)
			break;
		msleep(10);
	}

	if (i == 100)
		dev_warn(chip->dev, "SOC ready timed out\n");

	return qcom_fg_masked_write(chip, BATT_SOC_RESTART, RESTART_GO_BIT, 0);
}

static int qcom_fg_gen4_write_params(struct qcom_fg_chip *chip)
{
	struct device_node *np = chip->dev->of_node;
	u32 v;
	int cut_v = FG_CUTOFF_VOLT_MV, cut_c = FG_CUTOFF_CURR_MA;
	int term = FG_SYS_TERM_CURR_MA, empty = FG_EMPTY_VOLT_MV;
	int ki_low = FG_KI_COEFF_LOW_CHG, ki_med = FG_KI_COEFF_MED_CHG;
	int delta = FG_DELTA_SOC_THR;
	int ret;

	if (!of_property_read_u32(np, "qcom,fg-cutoff-voltage", &v))
		cut_v = v;
	if (!of_property_read_u32(np, "qcom,fg-cutoff-current", &v))
		cut_c = (s32)v;
	if (!of_property_read_u32(np, "qcom,fg-sys-term-current", &v))
		term = (s32)v;
	if (!of_property_read_u32(np, "qcom,fg-empty-voltage", &v))
		empty = v;
	if (!of_property_read_u32(np, "qcom,ki-coeff-low-chg", &v))
		ki_low = v;
	if (!of_property_read_u32(np, "qcom,ki-coeff-med-chg", &v))
		ki_med = v;
	if (!of_property_read_u32(np, "qcom,fg-delta-soc-thr", &v))
		delta = v;

	ret = qcom_fg_gen4_sram_encode(chip, CUTOFF_VOLT_WORD, 0, cut_v,
			FG_CUTOFF_VOLT_NUM, FG_CUTOFF_VOLT_DEN, 0, 2);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, CUTOFF_CURR_WORD, 0, cut_c,
			FG_CURRENT_NUM, FG_CURRENT_DEN, 0, 2);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, SYS_TERM_CURR_WORD, 0, term,
			FG_CURRENT_NUM, FG_CURRENT_DEN, 0, 2);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, VBATT_LOW_WORD, VBATT_LOW_OFFSET,
			empty, FG_VBATT_LOW_NUM, FG_VBATT_LOW_DEN,
			FG_VBATT_LOW_OFFSET, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, DELTA_MSOC_THR_WORD,
			DELTA_MSOC_THR_OFFSET, delta, FG_DELTA_SOC_NUM,
			FG_DELTA_SOC_DEN, 0, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, DELTA_BSOC_THR_WORD,
			DELTA_BSOC_THR_OFFSET, delta, FG_DELTA_SOC_NUM,
			FG_DELTA_SOC_DEN, 0, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, KI_COEFF_LOW_CHG_WORD,
			KI_COEFF_LOW_CHG_OFFSET, ki_low, FG_KI_COEFF_NUM,
			FG_KI_COEFF_DEN, 0, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, KI_COEFF_LOW_CHG_WORD,
			KI_COEFF_MED_CHG_OFFSET, ki_med, FG_KI_COEFF_NUM,
			FG_KI_COEFF_DEN, 0, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, KI_COEFF_LOW_DISCHG_WORD,
			KI_COEFF_LOW_DISCHG_OFFSET, FG_KI_COEFF_LOW_DISCHG,
			FG_KI_COEFF_NUM, FG_KI_COEFF_DEN, 0, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_encode(chip, KI_COEFF_MED_DISCHG_WORD,
			KI_COEFF_MED_DISCHG_OFFSET, FG_KI_COEFF_MED_DISCHG,
			FG_KI_COEFF_NUM, FG_KI_COEFF_DEN, 0, 1);
	if (ret)
		return ret;

	return qcom_fg_gen4_sram_encode(chip, KI_COEFF_HI_DISCHG_WORD,
			KI_COEFF_HI_DISCHG_OFFSET, FG_KI_COEFF_HI_DISCHG,
			FG_KI_COEFF_NUM, FG_KI_COEFF_DEN, 0, 1);
}

static int qcom_fg_gen4_load_profile(struct qcom_fg_chip *chip, bool *loaded)
{
	struct device_node *np = chip->dev->of_node;
	const u8 *profile;
	u8 val, zero[2] = {};
	int plen, ret;

	*loaded = false;
	profile = of_get_property(np, "qcom,fg-profile-data", &plen);
	if (!profile || plen != PROFILE_LEN) {
		dev_err(chip->dev,
			"missing or invalid qcom,fg-profile-data (len=%d, want %d)\n",
			plen, PROFILE_LEN);
		return -EINVAL;
	}

	/*
	 * Only load the profile when the gauge does not already carry one.
	 *
	 * The profile lives in PMIC SRAM, which survives an AP reboot (the PMIC
	 * stays powered), and the load sequence ends with HLOS_RESTART - which
	 * makes the gauge throw away its accumulated state and re-derive the
	 * state of charge from the open-circuit voltage.  Doing that on every
	 * boot is what made the reported charge jump by ~20 points across a
	 * single reboot (56% -> 77% on 2026-10-27) even though only ~1% of the
	 * pack had been used.  Load once, then leave the algorithm alone.
	 */
	{
		u8 integrity = 0;
		int rc = qcom_fg_gen4_sram_read(chip, PROFILE_INTEGRITY_WORD,
						PROFILE_INTEGRITY_OFFSET,
						&integrity, 1);

		dev_dbg(chip->dev,
			"profile integrity probe: rc=%d value=%#x\n", rc,
			integrity);
		if (!rc && (integrity & PROFILE_LOAD_BIT)) {
			dev_info(chip->dev,
				 "battery profile already present (integrity=%#x), keeping gauge state\n",
				 integrity);
			return 0;
		}
	}

	/* Quiesce the gauge algorithm while the profile is replaced. */
	ret = qcom_fg_masked_write(chip, BATT_SOC_RESTART, RESTART_GO_BIT, 0);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_write(chip, PROFILE_LOAD_WORD,
			PROFILE_LOAD_OFFSET, profile, PROFILE_LEN);
	if (ret) {
		dev_err(chip->dev, "failed to write battery profile: %d\n",
			ret);
		return ret;
	}

	/* Allow the algorithm to side-load voltage/current. */
	ret = qcom_fg_gen4_sram_masked_write(chip, SYS_CONFIG_WORD,
			SYS_CONFIG_OFFSET, BIT(0), BIT(0));
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_write(chip, FIRST_LOG_CURRENT_WORD,
			FIRST_LOG_CURRENT_OFFSET, zero, 2);
	if (ret)
		return ret;

	/* Mark the profile valid and ask the gauge to restart. */
	val = PROFILE_LOAD_BIT | HLOS_RESTART_BIT;
	ret = qcom_fg_gen4_sram_write(chip, PROFILE_INTEGRITY_WORD,
			PROFILE_INTEGRITY_OFFSET, &val, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_restart(chip);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_masked_write(chip, SYS_CONFIG_WORD,
			SYS_CONFIG_OFFSET, BIT(0), 0);
	if (ret)
		return ret;

	*loaded = true;
	dev_info(chip->dev, "battery profile loaded, gauge restarted\n");
	return 0;
}

/*
 * Nabu: seed the gauge's "actual battery capacity" SRAM word.
 *
 * The vendor driver learns this value over charge cycles and mirrors it into
 * SDAM; we have neither, so the word held an uninitialised value and every SOC
 * the model produced was scaled by it - measured on 2026-10-28 the reported
 * charge advanced 3.5x faster than the charge that actually went in
 * (148 mAh in -> +6% of 8720 mAh).  Seed it with the pack's design capacity;
 * the algorithm keeps maintaining it from there.
 */
static int qcom_fg_gen4_seed_capacity(struct qcom_fg_chip *chip)
{
	struct device_node *np = chip->dev->of_node;
	u16 cap_mah = 8720;
	u32 v;
	int ret;

	if (!of_property_read_u32(np, "qcom,fg-batt-capacity-mah", &v))
		cap_mah = v;

	ret = qcom_fg_gen4_sram_write(chip, FG4_ACT_BATT_CAP_WORD, 0,
				      (u8 *)&cap_mah, 2);
	if (!ret)
		dev_info(chip->dev, "gauge capacity seeded to %u mAh\n",
			 cap_mah);
	return ret;
}

/*
 * Nabu: ESR pulse threshold, the one gauge parameter the vendor writes at init
 * that we were still missing.  It sets the current step the gauge injects to
 * measure the battery's internal resistance, and the ESR model is what
 * compensates the IR drop when it maps voltage to state of charge - i.e. the
 * high-SOC end of the curve, which is exactly where our reported charge still
 * runs fast.
 */
static int qcom_fg_gen4_write_esr_thresh(struct qcom_fg_chip *chip)
{
	struct device_node *np = chip->dev->of_node;
	u32 ma = FG4_ESR_PULSE_DEFAULT_MA;
	u8 raw;

	of_property_read_u32(np, "qcom,fg-esr-pulse-thresh-ma", &ma);
	raw = DIV_ROUND_CLOSEST(ma * FG4_ESR_PULSE_NUMR, FG4_ESR_PULSE_DENR);
	if (!raw)
		raw = 1;

	return qcom_fg_gen4_sram_write(chip, FG4_ESR_PULSE_THRESH_WORD,
				       1, &raw, 1);
}

/*
 * Nabu: the current thresholds that tell the gauge which KI coefficient to use
 * while charging.  Without them the thresholds hold power-on values and the
 * gauge integrates charge with the wrong coefficient, which made the reported
 * charge advance ~1.7x faster than the charge actually going in while
 * discharge stayed close to accurate (measured 2026-10-28).
 */
#define NABU_SOC_PERIOD_MS	30000
#define NABU_SOC_REST_UA	50000	/* |I| below this counts as at rest */

static int qcom_fg_get_capacity_hw(struct qcom_fg_chip *chip, int *val)
{
	return chip->ops->get_capacity(chip, val);
}

static s32 qcom_fg_design_uah(struct qcom_fg_chip *chip)
{
	if (chip->batt_info && chip->batt_info->charge_full_design_uah > 0)
		return chip->batt_info->charge_full_design_uah;

	return 8720000;		/* nabu: 8720 mAh */
}

/*
 * nabu: integrate the battery current every 30 s and pull the result back
 * towards the gauge's monotonic SOC, quickly when the battery rests and gently
 * otherwise.  Skipping the integration when the elapsed time is large keeps a
 * suspend from being counted with the wrong (post-resume) current; the anchor
 * covers that gap because the gauge keeps counting in hardware.
 */
static void qcom_fg_soc_update(struct qcom_fg_chip *chip)
{
	s64 now = ktime_get_boottime_ns();
	s64 dt_ns = now - chip->soc_last_ns;
	s32 design = qcom_fg_design_uah(chip);
	int cur_ua = 0, hw_pct = 0;
	s32 target, step;

	chip->soc_last_ns = now;

	if (dt_ns > 0 && dt_ns <= 120 * NSEC_PER_SEC &&
	    !chip->ops->get_current(chip, &cur_ua)) {
		/* get_current() reports positive while discharging */
		chip->charge_now_uah -=
			(s32)((s64)cur_ua * dt_ns / (3600LL * NSEC_PER_SEC));
	}

	if (qcom_fg_get_capacity_hw(chip, &hw_pct)) {
		hw_pct = chip->soc_pct >= 0 ? chip->soc_pct : 50;
	}

	target = (s32)((s64)design * clamp(hw_pct, 0, 100) / 100);
	step = abs(cur_ua) < NABU_SOC_REST_UA ? 8 : 32;
	chip->charge_now_uah += (target - chip->charge_now_uah) / step;
	chip->charge_now_uah = clamp(chip->charge_now_uah, 0, design);

	chip->soc_pct = DIV_ROUND_CLOSEST((s64)chip->charge_now_uah * 100,
					  design);
	chip->soc_pct = clamp(chip->soc_pct, 0, 100);
}

static void qcom_fg_soc_work(struct work_struct *work)
{
	struct qcom_fg_chip *chip = container_of(to_delayed_work(work),
						 struct qcom_fg_chip, soc_work);

	qcom_fg_soc_update(chip);
	schedule_delayed_work(&chip->soc_work,
			      msecs_to_jiffies(NABU_SOC_PERIOD_MS));
}

static void qcom_fg_soc_init(struct qcom_fg_chip *chip)
{
	s32 design = qcom_fg_design_uah(chip);
	int pct = 50;

	if (qcom_fg_get_capacity_hw(chip, &pct))
		pct = 50;

	chip->soc_pct = clamp(pct, 0, 100);
	chip->charge_now_uah = (s32)((s64)design * chip->soc_pct / 100);
	chip->soc_last_ns = ktime_get_boottime_ns();

	INIT_DELAYED_WORK(&chip->soc_work, qcom_fg_soc_work);
	schedule_delayed_work(&chip->soc_work,
			      msecs_to_jiffies(NABU_SOC_PERIOD_MS));
}

static int qcom_fg_gen4_write_ki_threshs(struct qcom_fg_chip *chip)
{
	struct device_node *np = chip->dev->of_node;
	u32 lo_med = FG4_KI_THR_LO_MED_DEFAULT_MA;
	u32 med_hi = FG4_KI_THR_MED_HI_DEFAULT_MA;
	u8 lo_raw, hi_raw;
	int ret;

	of_property_read_u32(np, "qcom,ki-coeff-chg-low-med-thresh-ma", &lo_med);
	of_property_read_u32(np, "qcom,ki-coeff-chg-med-hi-thresh-ma", &med_hi);

	lo_raw = DIV_ROUND_CLOSEST(lo_med * FG4_KI_THR_NUMR, FG4_KI_THR_DENR);
	hi_raw = DIV_ROUND_CLOSEST(med_hi * FG4_KI_THR_NUMR, FG4_KI_THR_DENR);

	ret = qcom_fg_gen4_sram_write(chip, FG4_KI_THR_LO_MED_WORD,
				      FG4_KI_THR_LO_MED_OFFSET, &lo_raw, 1);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_sram_write(chip, FG4_KI_THR_MED_HI_WORD,
				      FG4_KI_THR_MED_HI_OFFSET, &hi_raw, 1);
	if (ret)
		return ret;

	dev_info(chip->dev, "KI thresholds: low-med %u mA (raw %u), med-hi %u mA (raw %u)\n",
		 lo_med, lo_raw, med_hi, hi_raw);
	return 0;
}

static int qcom_fg_gen4_configure(struct qcom_fg_chip *chip)
{
	bool reloaded;
	int ret;

	/* Load/restart the gauge before seeding its model parameters. */
	ret = qcom_fg_gen4_load_profile(chip, &reloaded);
	if (ret)
		return ret;

	ret = qcom_fg_gen4_write_ki_threshs(chip);
	if (ret)
		dev_warn(chip->dev, "failed to write KI thresholds: %d\n", ret);

	ret = qcom_fg_gen4_write_esr_thresh(chip);
	if (ret)
		dev_warn(chip->dev, "failed to write ESR pulse threshold: %d\n",
			 ret);

	ret = qcom_fg_gen4_seed_capacity(chip);
	if (ret)
		dev_warn(chip->dev, "failed to seed battery capacity: %d\n",
			 ret);

	ret = qcom_fg_gen4_write_params(chip);
	if (ret) {
		dev_err(chip->dev, "failed to write SOC parameters: %d\n", ret);
		return ret;
	}

	/*
	 * The first restart ran before the capacity/params were written;
	 * restart once more now so the gauge derives its SOC with the final
	 * model.  On subsequent boots (profile already present) reloaded is
	 * false, so the gauge state is kept as before.
	 */
	if (reloaded) {
		ret = qcom_fg_gen4_restart(chip);
		if (ret)
			dev_warn(chip->dev, "failed to restart gauge: %d\n", ret);

		/* In case the restart reset the learned-capacity word. */
		ret = qcom_fg_gen4_seed_capacity(chip);
		if (ret)
			dev_warn(chip->dev,
				 "failed to re-seed battery capacity: %d\n", ret);
		ret = qcom_fg_gen4_write_params(chip);
		if (ret)
			dev_warn(chip->dev,
				 "failed to rewrite SOC parameters: %d\n", ret);
	}

	return 0;
}

static int qcom_fg_probe(struct platform_device *pdev)
{
	struct power_supply_config supply_config = {};
	struct qcom_fg_chip *chip;
	const __be32 *prop_addr;
	int irq;
	u8 dma_status;
	bool error_present;
	int ret;

	chip = devm_kzalloc(&pdev->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->dev = &pdev->dev;
	chip->ops = of_device_get_match_data(&pdev->dev);

	chip->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!chip->regmap) {
		dev_err(chip->dev, "Failed to locate the regmap\n");
		return -ENODEV;
	}

	/* Get base address */
	prop_addr = of_get_address(pdev->dev.of_node, 0, NULL, NULL);
	if (!prop_addr) {
		dev_err(chip->dev, "Failed to read SOC base address from dt\n");
		return -EINVAL;
	}
	chip->base = be32_to_cpu(*prop_addr);

	/*
	 * Change the FG_MEM_INT interrupt to track IACS_READY
	 * condition instead of end-of-transaction. This makes sure
	 * that the next transaction starts only after the hw is ready.
	 * IACS_INTR_SRC_SLCT is BIT(3)
	 */
	ret = qcom_fg_masked_write(chip,
		MEM_INTF_IMA_CFG(chip), BIT(3), BIT(3));
	if (ret) {
		dev_err(chip->dev,
			"Failed to configure interrupt sourete: %d\n", ret);
		return ret;
	}

	ret = qcom_fg_clear_ima(chip, true);
	if (ret && ret != -EAGAIN) {
		dev_err(chip->dev, "Failed to clear IMA exception: %d\n", ret);
		return ret;
	}

	/* Check and clear DMA errors */
	ret = qcom_fg_read(chip, &dma_status, MEM_IF_DMA_STS(chip), 1);
	if (ret < 0) {
		dev_err(chip->dev, "Failed to read dma_status: %d\n", ret);
		return ret;
	}

	error_present = dma_status & (BIT(1) | BIT(2));
	ret = qcom_fg_masked_write(chip, MEM_IF_DMA_CTL(chip), BIT(0),
			error_present ? BIT(0) : 0);
	if (ret < 0) {
		dev_err(chip->dev, "Failed to write dma_ctl: %d\n", ret);
		return ret;
	}

	supply_config.drv_data = chip;
	supply_config.fwnode = dev_fwnode(&pdev->dev);

	chip->batt_psy = devm_power_supply_register(chip->dev,
			&batt_psy_desc, &supply_config);
	if (IS_ERR(chip->batt_psy)) {
		if (PTR_ERR(chip->batt_psy) != -EPROBE_DEFER)
			dev_err(&pdev->dev, "Failed to register battery\n");
		return PTR_ERR(chip->batt_psy);
	}

	platform_set_drvdata(pdev, chip);
	if (device_create_file(chip->dev, &dev_attr_sram_dump))
		dev_warn(chip->dev, "no sram_dump attribute\n");
	if (device_create_file(chip->dev, &dev_attr_soc_params))
		dev_warn(chip->dev, "no soc_params attribute\n");
	if (device_create_file(chip->dev, &dev_attr_profile_dump))
		dev_warn(chip->dev, "no profile_dump attribute\n");
	if (device_create_file(chip->dev, &dev_attr_full_soc_mark))
		dev_warn(chip->dev, "no full_soc_mark attribute\n");
	if (device_create_file(chip->dev, &dev_attr_full_soc_restore))
		dev_warn(chip->dev, "no full_soc_restore attribute\n");
	if (device_create_file(chip->dev, &dev_attr_soc_restart))
		dev_warn(chip->dev, "no soc_restart attribute\n");
	if (device_create_file(chip->dev, &dev_attr_hw_soc))
		dev_warn(chip->dev, "no hw_soc attribute\n");

	ret = power_supply_get_battery_info(chip->batt_psy, &chip->batt_info);
	if (ret) {
		dev_err(&pdev->dev, "Failed to get battery info: %d\n", ret);
		return ret;
	}

	/* Initialize SRAM */
	if (of_device_is_compatible(pdev->dev.of_node, "qcom,pmi8994-fg")) {
		irq = of_irq_get_byname(pdev->dev.of_node, "mem-avail");
		if (irq < 0) {
			dev_err(&pdev->dev, "Failed to get irq mem-avail byname: %d\n",
				irq);
			return irq;
		}

		init_completion(&chip->sram_access_granted);
		init_completion(&chip->sram_access_revoked);

		chip->sram_wq = create_singlethread_workqueue("qcom_fg");
		INIT_DELAYED_WORK(&chip->sram_release_access_work,
			qcom_fg_sram_release_access_worker);

		ret = devm_request_threaded_irq(chip->dev, irq, NULL,
						qcom_fg_handle_mem_avail,
						IRQF_ONESHOT, "mem-avail", chip);
		if (ret < 0) {
			dev_err(&pdev->dev, "Failed to request mem-avail IRQ: %d\n", ret);
			return ret;
		}

		spin_lock_init(&chip->sram_request_lock);
		spin_lock_init(&chip->sram_rw_lock);
		chip->sram_requests = 0;
	}

	/* Set default temperature thresholds */
	if (chip->ops->set_temp_threshold) {
		ret = chip->ops->set_temp_threshold(chip,
						POWER_SUPPLY_PROP_TEMP_MIN,
						BATT_TEMP_JEITA_COLD);
		if (ret) {
			dev_err(chip->dev,
				"Failed to set cold threshold: %d\n", ret);
			return ret;
		}

		ret = chip->ops->set_temp_threshold(chip,
						POWER_SUPPLY_PROP_TEMP_MAX,
						BATT_TEMP_JEITA_WARM);
		if (ret) {
			dev_err(chip->dev,
				"Failed to set warm threshold: %d\n", ret);
			return ret;
		}

		ret = chip->ops->set_temp_threshold(chip,
						POWER_SUPPLY_PROP_TEMP_ALERT_MIN,
						BATT_TEMP_JEITA_COOL);
		if (ret) {
			dev_err(chip->dev,
				"Failed to set cool threshold: %d\n", ret);
			return ret;
		}

		ret = chip->ops->set_temp_threshold(chip,
						POWER_SUPPLY_PROP_TEMP_ALERT_MAX,
						BATT_TEMP_JEITA_HOT);
		if (ret) {
			dev_err(chip->dev,
				"Failed to set hot threshold: %d\n", ret);
			return ret;
		}
	}

	/* Get soc-delta IRQ */
	irq = of_irq_get_byname(pdev->dev.of_node, "soc-delta");
	if (irq < 0) {
		dev_err(&pdev->dev, "Failed to get irq soc-delta byname: %d\n",
			irq);
		return irq;
	}

	ret = devm_request_threaded_irq(chip->dev, irq, NULL,
					qcom_fg_handle_soc_delta,
					IRQF_ONESHOT, "soc-delta", chip);
	if (ret < 0) {
		dev_err(&pdev->dev, "Failed to request soc-delta IRQ: %d\n", ret);
		return ret;
	}

	/* Optional: Get charger power supply for status checking */
	chip->chg_psy = power_supply_get_by_reference(dev_fwnode(chip->dev),
						      "power-supplies");
	if (chip->chg_psy == ERR_PTR(-ENODEV)) {
		/* No charger supply described in DT; battery still works */
		chip->chg_psy = NULL;
	} else if (IS_ERR(chip->chg_psy)) {
		return PTR_ERR(chip->chg_psy);
	} else if (chip->chg_psy == NULL) {
		/*
		 * Charger supply described in DT but not registered yet,
		 * retry probe later instead of silently running without it.
		 */
		return -EPROBE_DEFER;
	}

	if (chip->chg_psy) {
		union power_supply_propval propval;

		INIT_DELAYED_WORK(&chip->status_changed_work,
			qcom_fg_status_changed_worker);

		chip->nb.notifier_call = qcom_fg_notifier_call;
		ret = power_supply_reg_notifier(&chip->nb);
		if (ret) {
			dev_err(chip->dev,
				"Failed to register notifier: %d\n", ret);
			return ret;
		}

		/*
		 * Seed the initial status from the charger so the battery
		 * status does not fall back to the current-based detection
		 * (which oscillates around zero net current) when USB is
		 * already present at boot.
		 */
		ret = power_supply_get_property(chip->chg_psy,
						POWER_SUPPLY_PROP_STATUS,
						&propval);
		if (!ret)
			chip->status = propval.intval;
	}

	/*
	 * PM8150B ships no usable battery model on nabu, so push the vendor
	 * profile and SOC parameters into the gauge before userspace starts.
	 * A failure is not fatal: charging and the raw gauge still work.
	 */
	if (chip->ops == &ops_fg_gen4) {
		ret = qcom_fg_gen4_configure(chip);
		if (ret)
			dev_warn(chip->dev,
				 "PM8150B fuel gauge profile setup failed: %d\n",
				 ret);
	}

	qcom_fg_soc_init(chip);

	return 0;
}

static void qcom_fg_remove(struct platform_device *pdev)
{
	struct qcom_fg_chip *chip = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&chip->soc_work);

	power_supply_put_battery_info(chip->batt_psy, chip->batt_info);

	if(chip->sram_wq)
		destroy_workqueue(chip->sram_wq);

	return;
}

static const struct of_device_id fg_match_id_table[] = {
	{ .compatible = "qcom,pmi8994-fg", .data = &ops_fg },
	{ .compatible = "qcom,pmi8998-fg", .data = &ops_fg_gen3 },
	{ .compatible = "qcom,pm8150b-fg", .data = &ops_fg_gen4 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, fg_match_id_table);

static struct platform_driver qcom_fg_driver = {
	.probe = qcom_fg_probe,
	.remove = qcom_fg_remove,
	.driver = {
		.name = "qcom-fg",
		.of_match_table = fg_match_id_table,
	},
};

module_platform_driver(qcom_fg_driver);

MODULE_AUTHOR("Caleb Connolly <caleb@connolly.tech>");
MODULE_AUTHOR("Joel Selvaraj <jo@jsfamily.in>");
MODULE_AUTHOR("Yassine Oudjana <y.oudjana@protonmail.com>");
MODULE_DESCRIPTION("Qualcomm PMIC Fuel Gauge Driver");
MODULE_LICENSE("GPL v2");
