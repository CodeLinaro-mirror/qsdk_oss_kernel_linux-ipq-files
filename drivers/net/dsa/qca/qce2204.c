/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <linux/module.h>
#include <linux/phy.h>
#include <linux/netdevice.h>
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/regmap.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/phylink.h>
#include <linux/mdio.h>
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/gpio/consumer.h>
#include <linux/seq_file.h>
#include <net/dsa.h>
#include <linux/dsa/8021q.h>

#include "qce2204.h"
#include "qce2204_ppe.h"
#include "qce2204_ppe_regs.h"
#include "qce2204_ppe_mac.h"

uint8_t qce2204_fcgroup[QCE2204_NUM_PORTS] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
module_param_array(qce2204_fcgroup, byte, NULL, 0644);
MODULE_PARM_DESC(qce2204_fcgroup, "PPE EDMA fc_group id bind with each QCE2204 ports");

/**
 * qce2204_port_alloc_ppe_resources - Allocate PPE resources for a port
 * @priv: QCE2204 private data
 * @port: Port number
 *
 * Allocates VLAN translation index and calculates standalone VID for the port.
 * For user ports (1-4): allocates both user port RX index and CPU port TX index
 * CPU port doesn't need resource allocation (uses per-user-port cpu_in_vlan_xlt_idx)
 *
 * Return: 0 on success, negative error code on failure
 */
int qce2204_port_alloc_ppe_resources(struct qce2204_priv *priv, int port)
{
	struct qce2204_port_ppe_res *res;

	if (port >= QCE2204_NUM_PORTS)
		return -EINVAL;

	/* CPU port doesn't need resource allocation */
	if (port == priv->cpu_port) {
		dev_dbg(priv->dev, "CPU port doesn't need PPE resource allocation\n");
		return 0;
	}

	res = &priv->port_ppe_res[port];

	/* Skip if already allocated */
	if (res->allocated) {
		dev_dbg(priv->dev, "Port %d PPE resources already allocated\n", port);
		return 0;
	}

	/* Allocate user port RX VLAN translation index */
	res->in_vlan_xlt_idx = QCE2204_VLAN_XLT_BASE_USER_PORT +
			       (port - 1) * QCE2204_VLAN_XLT_USER_RX_ENTRIES;

	/* Allocate CPU port TX VLAN translation index for this user port */
	res->cpu_in_vlan_xlt_idx = QCE2204_VLAN_XLT_BASE_CPU_PORT + (port - 1);

	/* Calculate standalone VID for this port */
	res->standalone_vid = dsa_tag_8021q_standalone_vid(dsa_to_port(priv->ds, port));

	res->allocated = true;

	dev_info(priv->dev, "Port %d: allocated user RX XLT index %d, CPU TX XLT index %d, standalone VID 0x%x\n",
		 port, res->in_vlan_xlt_idx, res->cpu_in_vlan_xlt_idx, res->standalone_vid);

	return 0;
}

/**
 * qce2204_port_free_ppe_resources - Free PPE resources for a port
 * @priv: QCE2204 private data
 * @port: Port number
 */
void qce2204_port_free_ppe_resources(struct qce2204_priv *priv, int port)
{
	struct qce2204_port_ppe_res *res;

	if (port >= QCE2204_NUM_PORTS)
		return;

	res = &priv->port_ppe_res[port];

	if (!res->allocated)
		return;

	dev_info(priv->dev, "Port %d: freeing VLAN XLT index %d\n",
		 port, res->in_vlan_xlt_idx);

	res->in_vlan_xlt_idx = 0;
	res->standalone_vid = 0;
	res->allocated = false;
}


/* MDIO register access */
static inline void qce2204_addr_split(u32 regaddr, u16 *reg_low, u16 *reg_mid, u16 *reg_high)
{
	*reg_low = FIELD_GET(GENMASK(3, 0), regaddr);
	*reg_low &= 0xc;
	*reg_low <<= 1;
	*reg_mid = FIELD_GET(GENMASK(19, 4), regaddr);
	*reg_high = FIELD_GET(GENMASK(23, 20), regaddr);
	*reg_high <<= 1;
	*reg_high |= BIT(0);
}

int qce2204_mdio_read(struct mii_bus *bus, int addr, u32 reg, u32 *val)
{
	u16 reg_low, reg_mid, reg_high;
	int ret, data;

	qce2204_addr_split(reg, &reg_low, &reg_mid, &reg_high);

	mutex_lock(&bus->mdio_lock);

	ret = __mdiobus_write(bus, addr, reg_high & 0x1f, reg_mid);
	if (ret)
		goto unlock;

	usleep_range(100, 200);
	ret = __mdiobus_read(bus, addr, reg_low);
	if (ret >= 0) {
		data = ret;
		ret = __mdiobus_read(bus, addr, (reg_low | BIT(2)));
		if (ret >= 0)
			*val = data | ret << 16;
	}

unlock:
	mutex_unlock(&bus->mdio_lock);

	return ret < 0 ? ret : 0;
}

int qce2204_mdio_write(struct mii_bus *bus, int addr, u32 reg, u32 val)
{
	u16 reg_low, reg_mid, reg_high;
	int ret;

	qce2204_addr_split(reg, &reg_low, &reg_mid, &reg_high);

	mutex_lock(&bus->mdio_lock);

	ret = __mdiobus_write(bus, addr, reg_high & 0x1f, reg_mid);
	if (ret)
		goto unlock;

	usleep_range(100, 200);
	ret = __mdiobus_write(bus, addr, reg_low, lower_16_bits(val));
	if (!ret)
		ret = __mdiobus_write(bus, addr, (reg_low | BIT(2)), upper_16_bits(val));

unlock:
	mutex_unlock(&bus->mdio_lock);

	return ret;
}

/* Regmap bus implementation */
static int qce2204_regmap_read(void *context, unsigned int reg, unsigned int *val)
{
	struct qce2204_priv *priv = context;
	int ret;

	if (!priv->bus || !priv->addr)
		return -ENODEV;

	/* Add base offset firstly */
	reg += priv->reg_base_offset;

	ret = qce2204_mdio_read(priv->bus, priv->addr, reg, val);
	if (ret)
		dev_err(priv->dev, "Register read failed: reg=0x%x, ret=%d\n", reg, ret);

	return ret;
}

static int qce2204_regmap_write(void *context, unsigned int reg, unsigned int val)
{
	struct qce2204_priv *priv = context;
	int ret;

	if (!priv->bus || !priv->addr)
		return -ENODEV;

	/* Add base offset firstly */
	reg += priv->reg_base_offset;

	ret = qce2204_mdio_write(priv->bus, priv->addr, reg, val);
	if (ret)
		dev_err(priv->dev, "Register write failed: reg=0x%x, val=0x%x, ret=%d\n", reg, val, ret);

	return ret;
}

static const struct regmap_bus qce2204_regmap_bus = {
	.reg_write = qce2204_regmap_write,
	.reg_read = qce2204_regmap_read,
	.val_format_endian_default = REGMAP_ENDIAN_NATIVE,
};

static void qce2204_parse_bp_mode(struct qce2204_priv *priv)
{
	priv->bp_mode = QCE2204_BP_QUEUE;

	if (of_machine_is_compatible("qcom,ipq5424") ||
	    of_machine_is_compatible("qcom,ipq5332"))
		priv->bp_mode = QCE2204_BP_EDMA;

	dev_info(priv->dev, "priv->bp_mode:%d\n", priv->bp_mode);
}

/* Port management - placeholder */
void qce2204_port_set_status(struct qce2204_priv *priv, int port, int enable)
{
	dev_dbg(priv->dev, "Port %d: %s\n", port, enable ? "enabled" : "disabled");
}

/* Queue hang detection: debugfs control interface
 *
 * Each switch instance exposes
 * /sys/kernel/debug/qce2k:<dev-name>/mq_hang_polling (a top-level directory
 * unique per switch) as a read/write interface:
 *   cat mq_hang_polling      -- show enabled state and statistics
 *   echo 1 > mq_hang_polling -- enable polling
 *   echo 0 > mq_hang_polling -- disable polling and reset all counters
 */
static int qce2204_queue_hang_show(struct seq_file *m, void *v)
{
	struct qce2204_priv *priv = m->private;
	u32 flush_ok   = READ_ONCE(priv->queue_flush_ok_cnt);
	u32 flush_fail = READ_ONCE(priv->queue_flush_fail_cnt);
	u32 total_flush = flush_ok + flush_fail;

	seq_printf(m, "poll_enabled  : %d\n",
		   atomic_read(&priv->queue_hang_poll_enabled));
	seq_printf(m, "hang_cnt      : %u\n", READ_ONCE(priv->queue_hang_cnt));
	seq_printf(m, "flush_ok_cnt  : %u\n", flush_ok);
	seq_printf(m, "flush_fail_cnt: %u\n", flush_fail);

	if (total_flush) {
		u32 rate100 = flush_ok * 10000 / total_flush;

		seq_printf(m, "flush_success : %u.%02u%%\n",
			   rate100 / 100, rate100 % 100);
	} else {
		seq_puts(m, "flush_success : N/A\n");
	}

	return 0;
}

static int qce2204_queue_hang_open(struct inode *inode, struct file *file)
{
	return single_open(file, qce2204_queue_hang_show, inode->i_private);
}

static ssize_t qce2204_queue_hang_write(struct file *file,
					const char __user *buf,
					size_t count, loff_t *ppos)
{
	struct qce2204_priv *priv = file_inode(file)->i_private;
	char kbuf[4];
	int val;

	if (!count || count > sizeof(kbuf) - 1)
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	kbuf[count] = '\0';
	if (kstrtoint(strstrip(kbuf), 10, &val))
		return -EINVAL;

	if (val) {
		/* Queue hang detection only applies to none-tag mode DSA */
		if (priv->tag_protocol != DSA_TAG_PROTO_NONE) {
			dev_info(priv->dev,
				 "queue hang polling only supported in none-tag mode\n");
			return -EOPNOTSUPP;
		}

		atomic_set(&priv->queue_hang_poll_enabled, 1);
		schedule_delayed_work(&priv->queue_hang_work,
				      msecs_to_jiffies(QCE2204_QUEUE_HANG_POLL_INTERVAL_MS));
	} else {
		atomic_set(&priv->queue_hang_poll_enabled, 0);
		qce2204_ppe_queue_hang_work_stop(priv);
	}

	dev_info(priv->dev, "queue hang polling %s\n",
		 val ? "enabled" : "disabled");

	return count;
}

static const struct file_operations qce2204_queue_hang_fops = {
	.owner		= THIS_MODULE,
	.open		= qce2204_queue_hang_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
	.write		= qce2204_queue_hang_write,
};

/**
 * qce2204_queue_hang_debugfs_setup() - Create the queue hang debugfs interface
 * @priv: QCE2204 private data
 *
 * Each instance creates its own top-level debugfs directory "qce2k:<dev-name>"
 * (unique per switch) and places the control file "mq_hang_polling" inside it.
 */
static void qce2204_queue_hang_debugfs_setup(struct qce2204_priv *priv)
{
	char name[64];

	scnprintf(name, sizeof(name), "%s:%s", QCE2204_QUEUE_HANG_DEBUGFS_ROOT,
		  dev_name(priv->dev));

	priv->root_dentry = debugfs_create_dir(name, NULL);
	if (IS_ERR(priv->root_dentry)) {
		dev_warn(priv->dev, "Unable to create debugfs /%s directory\n", name);
		priv->root_dentry = NULL;
		return;
	}

	priv->queue_hang_dentry =
		debugfs_create_file(QCE2204_QUEUE_HANG_DEBUGFS_NAME, 0644,
				    priv->root_dentry, priv,
				    &qce2204_queue_hang_fops);
	if (IS_ERR_OR_NULL(priv->queue_hang_dentry))
		dev_warn(priv->dev, "Failed to create debugfs/%s\n",
			 QCE2204_QUEUE_HANG_DEBUGFS_NAME);
}

/**
 * qce2204_queue_hang_debugfs_remove() - Remove the queue hang debugfs interface
 * @priv: QCE2204 private data
 *
 * Removes this instance's top-level directory and the control file within.
 */
static void qce2204_queue_hang_debugfs_remove(struct qce2204_priv *priv)
{
	debugfs_remove_recursive(priv->root_dentry);
	priv->root_dentry = NULL;
	priv->queue_hang_dentry = NULL;
}

/* Release everything qce2204_setup() brought up. Shared by the setup error
 * path and .teardown, which are mutually exclusive: DSA does not call
 * .teardown when .setup fails.
 */
static void qce2204_hw_deinit(struct qce2204_priv *priv)
{
	qce2204_cleanup_port_clocks_resets(priv);
	qce2204_cleanup_switch_clocks_resets(priv);
	qce2204_port_pcs_deinit(priv);
}

/* DSA operations - placeholder implementations */
static int qce2204_setup(struct dsa_switch *ds)
{
	struct qce2204_priv *priv = ds->priv;
	struct dsa_port *dp;
	u32 val;
	int ret;

	dev_info(priv->dev, "Setting up QCE2204 switch, address %d\n", priv->addr);

	dsa_switch_for_each_cpu_port(dp, ds) {
		priv->cpu_port = dp->index;
		dev_info(priv->dev, "CPU port: %d\n", dp->index);
	}

	/* PCS must come up before the switch clocks, since the switch clock
	 * controller consumes the raw clocks supplied by the PCS.
	 */
	ret = qce2204_port_pcs_init(priv);
	if (ret) {
		dev_err(priv->dev, "Port PCS init failed: %d\n", ret);
		return ret;
	}

	ret = qce2204_ahb_clk_set_rate(priv, QCE2204_AHB_CLK_RATE_104M);
	if (ret) {
		dev_err(priv->dev, "Failed to set ahb clock to 104Mhz: %d\n", ret);
		goto err_cleanup;
	}

	ret = qce2204_init_switch_clocks_resets(priv);
	if (ret) {
		dev_err(priv->dev, "Failed to init switch clocks/resets: %d\n", ret);
		goto err_cleanup;
	}

	ret = qce2204_init_port_clocks_resets(priv);
	if (ret) {
		dev_err(priv->dev, "Failed to init port clocks/resets: %d\n", ret);
		goto err_cleanup;
	}

	/* Verify chip ID now that the switch clocks/resets are up */
	ret = regmap_read(priv->regmap, QCE2204_PPE_SWITCH_ID_ADDR, &val);
	if (ret) {
		dev_err(priv->dev, "Failed to read chip ID from 0x%08x\n",
			QCE2204_PPE_SWITCH_ID_ADDR);
		goto err_cleanup;
	}

	priv->switch_id = QCE2204_PPE_SWITCH_ID_GET_DEVICE_ID(val);
	priv->switch_revision = QCE2204_PPE_SWITCH_ID_GET_REV_ID(val);

	if (priv->switch_id != QCE2204_CHIP_ID) {
		dev_err(priv->dev, "Unsupported chip ID: 0x%02x\n", priv->switch_id);
		ret = -ENODEV;
		goto err_cleanup;
	}

	dev_info(priv->dev, "QCE2204 detected, ID 0x%02x, rev 0x%02x\n",
		 priv->switch_id, priv->switch_revision);

	ret = qce2204_ppe_hw_init(priv);
	if (ret) {
		dev_err(priv->dev, "PPE init failed: %d\n", ret);
		goto err_cleanup;
	}

	ret = qce2204_port_mac_init(priv);
	if (ret) {
		dev_err(priv->dev, "Port MAC init failed: %d\n", ret);
		goto err_cleanup;
	}

	dsa_switch_for_each_user_port(dp, ds) {
		qce2204_port_set_status(priv, dp->index, 0);

		/* Allocate PPE resources for each user port
		 * This also allocates CPU port TX index for this user port
		 */
		ret = qce2204_port_alloc_ppe_resources(priv, dp->index);
		if (ret) {
			dev_err(priv->dev, "Failed to allocate PPE resources for port %d: %d\n",
				dp->index, ret);
			goto err_cleanup;
		}
	}

	dev_info(priv->dev, "Setup completed.\n");

	qce2204_ppe_queue_hang_work_start(priv);
	qce2204_queue_hang_debugfs_setup(priv);

	return 0;

err_cleanup:
	qce2204_hw_deinit(priv);

	return ret;
}

static void qce2204_teardown(struct dsa_switch *ds)
{
	struct qce2204_priv *priv = ds->priv;

	/* Stop the poller before the clocks go away, or it keeps touching PPE
	 * registers with the switch clocks already released.
	 */
	qce2204_queue_hang_debugfs_remove(priv);
	qce2204_ppe_queue_hang_work_stop(priv);
	qce2204_hw_deinit(priv);
}

static enum dsa_tag_protocol qce2204_get_tag_protocol(struct dsa_switch *ds, int port,
							       enum dsa_tag_protocol mp)
{
	struct qce2204_priv *priv = ds->priv;

	/* Initialize tag protocol to default */
	priv->tag_protocol = DSA_TAG_PROTO_NONE;

	return DSA_TAG_PROTO_NONE;
}

/* Both qca_8021q and qca_4b can insert an ATH header, which defeats the
 * conduit's TX checksum engine, so the stack has to compute it.
 *
 * This must not be gated on qce2204_fcgroup: the driver is loaded at boot,
 * and to keep the original MHT HOLB command sequence the fc_group ids are
 * only written through the (0644) module param afterwards. Writing that
 * param does not re-run .change_tag_protocol, so a verdict taken here while
 * the array is still unset would leave HW checksum offload enabled for
 * ATH-tagged frames once HOLB is turned on. The per-port fc_group id is
 * instead evaluated per packet by the tagger.
 */
static bool qce2204_proto_needs_sw_csum(enum dsa_tag_protocol proto)
{
	return qce2204_proto_needs_vp_tagging(proto);
}

static int qce2204_change_tag_protocol(struct dsa_switch *ds, enum dsa_tag_protocol proto)
{
	struct qce2204_priv *priv = ds->priv;
	struct dsa_port *dp;
	int ret;

	/* Check if protocol is supported */
	switch (proto) {
	case DSA_TAG_PROTO_NONE:
	case DSA_TAG_PROTO_QCA:
	case DSA_TAG_PROTO_QCA_8021Q:
	case DSA_TAG_PROTO_4B_QCA:
		break;
	default:
		dev_err(priv->dev, "Unsupported tag protocol: %d\n", proto);
		return -EOPNOTSUPP;
	}

	/* If already using this protocol, nothing to do */
	if (priv->tag_protocol == proto) {
		dev_dbg(priv->dev, "Already using tag protocol %d\n", proto);
		return 0;
	}

	dev_info(priv->dev, "Changing tag protocol from %d to %d\n", priv->tag_protocol, proto);

	/* Teardown old protocol configuration */
	if (priv->tag_protocol == DSA_TAG_PROTO_QCA_8021Q) {
		ret = qce2204_teardown_8021q_global(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to teardown global 8021Q config: %d\n", ret);
			return ret;
		}
		dsa_switch_for_each_user_port(dp, ds) {
			ret = qce2204_teardown_8021q_tagging(priv, dp->index);
			if (ret) {
				dev_err(priv->dev, "Failed to teardown 8021Q tagging for port %d: %d\n",
					dp->index, ret);
				return ret;
			}
		}
	} else if (priv->tag_protocol == DSA_TAG_PROTO_4B_QCA) {
		/* Restore ATH tag configuration if needed */
		ret = qce2204_teardown_cpu_port_athtag(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to restore ATH tag: %d\n", ret);
			return ret;
		}
	} else if (priv->tag_protocol == DSA_TAG_PROTO_NONE) {
		/* Teardown none tag VSI configuration */
		ret = qce2204_teardown_none_tag_vsi(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to teardown none tag VSI: %d\n", ret);
			return ret;
		}

		/* Teardown none tag RSTP configuration */
		ret = qce2204_teardown_none_tag_rstp(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to teardown none tag RSTP: %d\n", ret);
			return ret;
		}
	}

	/* Setup new protocol configuration */
	if (proto == DSA_TAG_PROTO_QCA_8021Q) {
		ret = qce2204_setup_8021q_global(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to setup global 8021Q config: %d\n", ret);
			return ret;
		}
		dsa_switch_for_each_user_port(dp, ds) {
			ret = qce2204_setup_8021q_tagging(priv, dp->index);
			if (ret) {
				dev_err(priv->dev, "Failed to setup 8021Q tagging for port %d: %d\n",
					dp->index, ret);
				return ret;
			}
		}
	} else if (proto == DSA_TAG_PROTO_4B_QCA) {
		/* Configure ATH tag */
		ret = qce2204_setup_cpu_port_athtag(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to config ATH tag: %d\n", ret);
			return ret;
		}
	} else if (proto == DSA_TAG_PROTO_NONE) {
		/* Setup none tag VSI configuration */
		ret = qce2204_setup_none_tag_vsi(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to setup none tag VSI: %d\n", ret);
			return ret;
		}

		/* Setup none tag RSTP configuration */
		ret = qce2204_setup_none_tag_rstp(priv);
		if (ret) {
			dev_err(priv->dev, "Failed to setup none tag RSTP: %d\n", ret);
			return ret;
		}
	}

	ret = qce2204_ppe_crosschip_q2q_backpressure_enable(priv, false);
	if (ret) {
		dev_err(priv->dev, "Failed to disable crosschip q2q BP: %d\n", ret);
		return ret;
	}

	priv->tag_protocol = proto;

	ret = qce2204_ppe_crosschip_q2q_backpressure_enable(priv, true);
	if (ret) {
		dev_err(priv->dev, "Failed to enable crosschip q2q BP: %d\n", ret);
		return ret;
	}

	/* Assigned here, not in .connect_tag_protocol: dsa_slave_setup_tagger()
	 * consumes this bit before the TAG_PROTO_CONNECT notifier runs.
	 * Unconditional so switching back to a protocol that does not need it
	 * clears the bit.
	 */
	ds->needs_sw_csum = qce2204_proto_needs_sw_csum(proto);

	dev_info(priv->dev, "Tag protocol changed to %d successfully\n", proto);
	return 0;
}

static int qce2204_port_enable(struct dsa_switch *ds, int port, struct phy_device *phy)
{
	struct qce2204_priv *priv = ds->priv;
	qce2204_port_set_status(priv, port, 1);
	priv->port_enabled_map |= BIT(port);
	return 0;
}

static void qce2204_port_disable(struct dsa_switch *ds, int port)
{
	struct qce2204_priv *priv = ds->priv;
	qce2204_port_set_status(priv, port, 0);
	priv->port_enabled_map &= ~BIT(port);
}

static int qce2204_port_vlan_filtering(struct dsa_switch *ds, int port,
					       bool vlan_filtering,
					       struct netlink_ext_ack *extack)
{
	return 0;
}

static int qce2204_port_vlan_add(struct dsa_switch *ds, int port,
				 const struct switchdev_obj_port_vlan *vlan,
				 struct netlink_ext_ack *extack)
{
	return 0;
}

static int qce2204_port_vlan_del(struct dsa_switch *ds, int port,
				 const struct switchdev_obj_port_vlan *vlan)
{
	return 0;
}

static int qce2204_port_fdb_add(struct dsa_switch *ds, int port,
				const unsigned char *addr, u16 vid,
				struct dsa_db db)
{
	return 0;
}

static int qce2204_port_fdb_del(struct dsa_switch *ds, int port,
				const unsigned char *addr, u16 vid,
				struct dsa_db db)
{
	return 0;
}

static int qce2204_port_fdb_dump(struct dsa_switch *ds, int port,
				 dsa_fdb_dump_cb_t *cb, void *data)
{
	return 0;
}

static int qce2204_port_bridge_join(struct dsa_switch *ds, int port,
				    struct dsa_bridge bridge,
				    bool *tx_fwd_offload,
				    struct netlink_ext_ack *extack)
{
	return 0;
}

static void qce2204_port_bridge_leave(struct dsa_switch *ds, int port,
				      struct dsa_bridge bridge)
{
}

static int qce2204_port_pre_bridge_flags(struct dsa_switch *ds, int port,
					 struct switchdev_brport_flags flags,
					 struct netlink_ext_ack *extack)
{
	if (flags.mask & ~BR_HAIRPIN_MODE)
		return -EINVAL;

	return 0;
}

static int qce2204_port_bridge_flags(struct dsa_switch *ds, int port,
				     struct switchdev_brport_flags flags,
				     struct netlink_ext_ack *extack)
{
	return 0;
}

static void qce2204_port_stp_state_set(struct dsa_switch *ds, int port, u8 state)
{
	struct qce2204_priv *priv = ds->priv;
	struct qce2204_ppe_stp_state_cfg stp_cfg;
	int ret;

	/* Skip CPU port */
	if (dsa_is_cpu_port(ds, port))
		return;

	/* Configure MTU with drop action for oversized packets */
	stp_cfg.stp_state = state;

	ret = qce2204_ppe_stp_state_set(priv, port, &stp_cfg);
	if (ret) {
		dev_err(priv->dev, "Failed to set STP for port %d: %d\n", port, ret);
		return;
	}

	dev_dbg(priv->dev, "Port %d STP set to %d\n", port, state);
	return;
}

static void qce2204_port_fast_age(struct dsa_switch *ds, int port)
{
}

static int qce2204_port_change_mtu(struct dsa_switch *ds, int port, int new_mtu)
{
	struct qce2204_priv *priv = ds->priv;
	struct qce2204_ppe_port_mtu_cfg mtu_cfg;
	struct qce2204_ppe_port_mru_cfg mru_cfg;
	struct dsa_port *cpu_dp;
	int ret, mtu_val;

	/* Skip CPU port */
	if (dsa_is_cpu_port(ds, port))
		return 0;

	/* Align with PPE port's MTU, dsa_slave_change_mtu/ppe_drv_port_mtu_mru_set */
	cpu_dp = dsa_to_port(ds, priv->cpu_port);
	mtu_val = new_mtu + ETH_HLEN +
				cpu_dp->tag_ops->needed_headroom +
				cpu_dp->tag_ops->needed_tailroom;

	/* Configure MTU with rdt cpu action for oversized packets */
	mtu_cfg.mtu = mtu_val;
	mtu_cfg.mtu_cmd = QCE2204_PPE_ACTION_REDIRECT_TO_CPU;

	ret = qce2204_ppe_port_mtu_set(priv, port, &mtu_cfg);
	if (ret) {
		dev_err(priv->dev, "Failed to set MTU for port %d: %d\n", port, ret);
		return ret;
	}

	/* Configure MRU with rdt cpu action for oversized packets */
	mru_cfg.mru = mtu_val;
	mru_cfg.mru_cmd = QCE2204_PPE_ACTION_REDIRECT_TO_CPU;

	ret = qce2204_ppe_port_mru_set(priv, port, &mru_cfg);
	if (ret) {
		dev_err(priv->dev, "Failed to set MRU for port %d: %d\n", port, ret);
		return ret;
	}

	dev_dbg(priv->dev, "Port %d MTU/MRU set to %d\n", port, mtu_val);
	return 0;
}

static int qce2204_port_max_mtu(struct dsa_switch *ds, int port)
{
	return QCE2204_MAX_FRAME_SIZE - ETH_HLEN - VLAN_HLEN - ETH_FCS_LEN;
}

static int qce2204_set_ageing_time(struct dsa_switch *ds, unsigned int ageing_time)
{
	return 0;
}

static int qce2204_set_mac_eee(struct dsa_switch *ds, int port, struct ethtool_eee *e)
{
	return 0;
}

static int qce2204_connect_tag_protocol(struct dsa_switch *ds,
					enum dsa_tag_protocol proto)
{
	struct qce2204_priv *priv = ds->priv;
	struct qca_tagger_data *tagger_data = ds->tagger_data;

	if (!tagger_data)
		return 0;

	switch (proto) {
	case DSA_TAG_PROTO_QCA_8021Q:
		/* xmit_tpid is only consumed by qca_8021q_tag_xmit(); other
		 * protocols never read it, so it is only set here.
		 */
		tagger_data->xmit_tpid = (priv->bp_mode == QCE2204_BP_QUEUE) ?
					  ETH_P_DSA_8021Q : ETH_P_8021Q;
		fallthrough;
	case DSA_TAG_PROTO_4B_QCA:
		/* Point at the module param array unconditionally: its entries
		 * are filled in after boot by the MHT HOLB command sequence,
		 * long after this runs. The tagger checks the per-port id
		 * (< QCE2204_FCGROUP_MAX) on every packet, so unset 0xff
		 * entries are already a no-op.
		 */
		tagger_data->fc_group = qce2204_fcgroup;
		break;
	default:
		/* tagger_data is persistent across tag protocol switches, so
		 * drop the fc_group installed by a previous protocol.
		 */
		tagger_data->fc_group = NULL;
		break;
	}

	return 0;
}

static const struct dsa_switch_ops qce2204_switch_ops = {
	.phylink_get_caps	= qce2204_phylink_get_caps,
	.phylink_mac_select_pcs	= qce2204_phylink_mac_select_pcs,
	.phylink_mac_config	= qce2204_phylink_mac_config,
	.phylink_mac_link_down	= qce2204_phylink_mac_link_down,
	.phylink_mac_link_up	= qce2204_phylink_mac_link_up,
	.get_tag_protocol	= qce2204_get_tag_protocol,
	.change_tag_protocol	= qce2204_change_tag_protocol,
	.connect_tag_protocol	= qce2204_connect_tag_protocol,
	.setup			= qce2204_setup,
	.teardown		= qce2204_teardown,
	.port_enable		= qce2204_port_enable,
	.port_disable		= qce2204_port_disable,
	.port_vlan_filtering	= qce2204_port_vlan_filtering,
	.port_vlan_add		= qce2204_port_vlan_add,
	.port_vlan_del		= qce2204_port_vlan_del,
	.port_fdb_add		= qce2204_port_fdb_add,
	.port_fdb_del		= qce2204_port_fdb_del,
	.port_fdb_dump		= qce2204_port_fdb_dump,
	.port_bridge_join	= qce2204_port_bridge_join,
	.port_bridge_leave	= qce2204_port_bridge_leave,
	.port_pre_bridge_flags	= qce2204_port_pre_bridge_flags,
	.port_bridge_flags	= qce2204_port_bridge_flags,
	.port_stp_state_set	= qce2204_port_stp_state_set,
	.port_fast_age		= qce2204_port_fast_age,
	.get_strings		= qce2204_get_strings,
	.get_ethtool_stats	= qce2204_get_ethtool_stats,
	.get_sset_count		= qce2204_get_sset_count,
	.port_change_mtu	= qce2204_port_change_mtu,
	.port_max_mtu		= qce2204_port_max_mtu,
	.set_ageing_time	= qce2204_set_ageing_time,
	.set_mac_eee		= qce2204_set_mac_eee,
};

/* Regmap configuration */

static const struct regmap_range qce2204_readable_ranges[] = {
	/* All registers use relative addresses, offset added in regmap_read/write */

	/* NSS_SW_GLB_REG - Global control and chip ID */
	regmap_reg_range(0x00000000, 0x00000FFF),

	/* GMAC0-5 - Gigabit MAC modules */
	regmap_reg_range(0x00001000, 0x00001200), /* GMAC0 */
	regmap_reg_range(0x00001200, 0x00001400), /* GMAC1 */
	regmap_reg_range(0x00001400, 0x00001600), /* GMAC2 */
	regmap_reg_range(0x00001600, 0x00001800), /* GMAC3 */
	regmap_reg_range(0x00001800, 0x00001A00), /* GMAC4 */
	regmap_reg_range(0x00001A00, 0x00001C00), /* GMAC5 */

	/* PRX_CSR - Packet RX processing */
	regmap_reg_range(0x0000B000, 0x0000E960),

	/* IPE_IV_REG - IV processing */
	regmap_reg_range(0x0000F000, 0x0001A000),

	/* IPO_CSR - IPO processing */
	regmap_reg_range(0x000B0000, 0x000BFFFF),

	/* IPR_CSR - IPR processing */
	regmap_reg_range(0x001E0000, 0x001EFFFF),

	/* IPE_L3_CSR - L3 packet processing */
	regmap_reg_range(0x00200828, 0x00206000),

	/* TM_REG - Traffic manager */
	regmap_reg_range(0x00400000, 0x0047A800),

	/* XGMAC0-1 - 10G MAC modules */
	regmap_reg_range(0x00500000, 0x00504000), /* XGMAC0 */
	regmap_reg_range(0x00504000, 0x00508000), /* XGMAC1 */

	/* IPE_L2_CSR - L2 packet processing */
	regmap_reg_range(0x00540000, 0x00581100),

	/* PTX_CSR - Packet TX processing */
	regmap_reg_range(0x00600000, 0x00629000),

	/* IPE_PC_REG - PC processing */
	regmap_reg_range(0x00700000, 0x0070FFFF),

	/* BM_CSR - Buffer manager */
	regmap_reg_range(0x00800000, 0x0080FFFF),

	/* QM_REG - Queue manager */
	regmap_reg_range(0x00A00000, 0x00BF8000),
};

static const struct regmap_access_table qce2204_readable_table = {
	.yes_ranges = qce2204_readable_ranges,
	.n_yes_ranges = ARRAY_SIZE(qce2204_readable_ranges),
};

static const struct regmap_config qce2204_regmap_config = {
	.reg_bits = 32,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = 0x00BF8000,  /* Relative address, offset added in regmap_read/write */
	.rd_table = &qce2204_readable_table,
	.wr_table = &qce2204_readable_table,
	.cache_type = REGCACHE_NONE,
	.fast_io = false,
};

static int qce2204_mdio_probe(struct mdio_device *mdiodev)
{
	struct device *dev = &mdiodev->dev;
	struct qce2204_priv *priv;
	struct dsa_switch *ds;
	int ret;

	/* Upper bound is already enforced by the MDIO core */
	if (mdiodev->addr < QCE2204_MDIO_SWITCH_ADDR_OFFSET) {
		dev_err(dev, "Invalid switch MDIO address %d\n", mdiodev->addr);
		return -EINVAL;
	}

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->bus = mdiodev->bus;
	priv->addr = mdiodev->addr;
	mutex_init(&priv->reg_mutex);

	priv->reg_base_offset = QCE2204_MDIO_PPE_REG_BASE_OFFSET;

	qce2204_parse_bp_mode(priv);

	/* Initialize regmap before reset so TDM depth config can use regmap_write */
	priv->regmap = devm_regmap_init(dev, &qce2204_regmap_bus, priv, &qce2204_regmap_config);
	if (IS_ERR(priv->regmap)) {
		ret = PTR_ERR(priv->regmap);
		dev_err(dev, "Failed to init regmap: %d\n", ret);
		return ret;
	}

	/* Switch clocks/resets and chip-ID detection happen in qce2204_setup(),
	 * so the core clock branch is not cycled across the -EPROBE_DEFER
	 * re-probes below.
	 */
	ds = devm_kzalloc(dev, sizeof(*ds), GFP_KERNEL);
	if (!ds)
		return -ENOMEM;

	ds->dev = dev;
	ds->num_ports = QCE2204_NUM_PORTS;
	ds->priv = priv;
	ds->ops = &qce2204_switch_ops;
	priv->ds = ds;

	dev_set_drvdata(dev, priv);

	ret = dsa_register_switch(ds);
	if (ret) {
		/* -EPROBE_DEFER is expected until the DSA conduit netdev is up.
		 * Probe holds no clocks/resets, so just propagate.
		 */
		if (ret != -EPROBE_DEFER)
			dev_err(dev, "Failed to register DSA switch: %d\n", ret);
		return ret;
	}

	dev_info(dev, "QCE2204 registered successfully\n");
	return 0;
}

static void qce2204_mdio_remove(struct mdio_device *mdiodev)
{
	struct qce2204_priv *priv = dev_get_drvdata(&mdiodev->dev);

	/* Everything setup brought up is released by .teardown */
	if (priv && priv->ds)
		dsa_unregister_switch(priv->ds);
}

static const struct of_device_id qce2204_of_match[] = {
	{ .compatible = "qcom,qce2204" },
	{ }
};
MODULE_DEVICE_TABLE(of, qce2204_of_match);

static struct mdio_driver qce2204_mdio_driver = {
	.probe = qce2204_mdio_probe,
	.remove = qce2204_mdio_remove,
	.mdiodrv.driver = {
		.name = "qce2204-switch",
		.of_match_table = qce2204_of_match,
	},
};

mdio_module_driver(qce2204_mdio_driver);

MODULE_AUTHOR("Qualcomm Innovation Center, Inc.");
MODULE_DESCRIPTION("Qualcomm QCE2204 Ethernet Switch Driver");
MODULE_LICENSE("GPL");
