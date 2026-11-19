// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2023 MediaTek Inc.
 */

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/rpmsg.h>
#include <linux/thermal.h>

#include "mtk_apu_pwr_ipi_rx.h"

struct mtk_apu_pwr_rpmsg {
	struct rpmsg_endpoint *ept;
	struct rpmsg_device *rpdev;
	enum mtk_apu_pwr_cmd curr_rpmsg_cmd;

	/* thermal */
	struct thermal_zone_device *mtk_apu_tz;
};

static int mtk_apu_pwr_rx_callback(struct rpmsg_device *rpdev, void *data,
				   int len, void *priv, u32 src)
{
	struct device *dev = &rpdev->dev;
	struct mtk_apu_pwr_rpmsg *power_rpmsg = priv;
	int cmd = *((int*)data);
	int ret = 0, temp = -1;
	struct mtk_apu_pwr_rpmsg_data rpmsg_data;

	if (!len) {
		dev_err(dev, "MTK APU power rpmsg received empty rply\n");
		return -EINVAL;
	}

	switch ((enum mtk_apu_pwr_cmd)cmd) {
	case MTK_APU_PWR_THERMAL_GET_TEMP:
		if (power_rpmsg->mtk_apu_tz == NULL) {
			temp = THERMAL_TEMP_INVALID;
		} else {
			ret = thermal_zone_get_temp(power_rpmsg->mtk_apu_tz, &temp);
			if (ret) {
				dev_err(dev, "%s: thermal zone get temp failed\n", __func__);
				temp = THERMAL_TEMP_INVALID;
			}
		}

		rpmsg_data.cmd = MTK_APU_PWR_THERMAL_GET_TEMP;
		rpmsg_data.data0 = temp;	/* thermal temperature */

		ret = rpmsg_send(power_rpmsg->ept, &rpmsg_data, sizeof(rpmsg_data));
		if (ret)
			dev_info(&power_rpmsg->rpdev->dev, "send reply failed: %d\n", ret);

		break;
	default:
		dev_err(dev, "%s: invalid cmd: %d\n", __func__, cmd);
		ret = -EINVAL;
		break;
	}

	return ret;
}

static struct thermal_zone_device *
mtk_apu_pwr_rx_get_tz(struct device *dev, const char *tz_name)
{
	struct of_phandle_args sensor_specs;
	struct platform_device *sensor_pdev;
	enum device_link_state status;
	struct device_node *tz_root, *tz_np;
	struct device_link *link;
	int ret;

	tz_root = of_find_node_by_name(NULL, "thermal-zones");
	if (!tz_root)
		return ERR_PTR(-ENODEV);

	tz_np = of_get_child_by_name(tz_root, tz_name);
	of_node_put(tz_root);
	if (!tz_np)
		return ERR_PTR(-ENODEV);

	if (!of_device_is_available(tz_np)) {
		of_node_put(tz_np);
		return ERR_PTR(-ENODEV);
	}

	ret = of_parse_phandle_with_args(tz_np, "thermal-sensors",
					 "#thermal-sensor-cells", 0,
					 &sensor_specs);
	of_node_put(tz_np);
	if (ret)
		return ERR_PTR(ret);

	if (!of_device_is_available(sensor_specs.np)) {
		of_node_put(sensor_specs.np);
		return ERR_PTR(-ENODEV);
	}

	sensor_pdev = of_find_device_by_node(sensor_specs.np);
	of_node_put(sensor_specs.np);
	if (!sensor_pdev)
		return ERR_PTR(-EPROBE_DEFER);

	device_lock(&sensor_pdev->dev);
	if (sensor_pdev->dev.links.status == DL_DEV_NO_DRIVER ||
	    sensor_pdev->dev.links.status == DL_DEV_PROBING) {
		device_unlock(&sensor_pdev->dev);
		put_device(&sensor_pdev->dev);
		return ERR_PTR(-EPROBE_DEFER);
	}

	link = device_link_add(dev, &sensor_pdev->dev,
			       DL_FLAG_AUTOPROBE_CONSUMER);
	status = link ? READ_ONCE(link->status) : DL_STATE_NONE;
	device_unlock(&sensor_pdev->dev);
	put_device(&sensor_pdev->dev);
	if (!link)
		return ERR_PTR(-EINVAL);

	if (status != DL_STATE_CONSUMER_PROBE)
		return ERR_PTR(-EPROBE_DEFER);

	return thermal_zone_get_zone_by_name(tz_name);
}

static int mtk_apu_pwr_rx_probe(struct rpmsg_device *rpdev)
{
	struct device *dev = &rpdev->dev;
	struct rpmsg_channel_info chinfo = {};
	struct mtk_apu_pwr_rpmsg *power_rpmsg;
	struct device_node *node = dev->of_node;
	const char *tz_name;

	power_rpmsg = devm_kzalloc(dev, sizeof(*power_rpmsg), GFP_KERNEL);
	if (!power_rpmsg)
		return -ENOMEM;

	power_rpmsg->rpdev = rpdev;

	if (of_property_read_string(node, "apusys,thermal-zones", &tz_name)) {
		dev_err(dev, "%s: mtk apu thermal-zones name no found\n", __func__);
	} else {
		power_rpmsg->mtk_apu_tz = mtk_apu_pwr_rx_get_tz(dev, tz_name);
		if (IS_ERR(power_rpmsg->mtk_apu_tz)) {
			if (PTR_ERR(power_rpmsg->mtk_apu_tz) == -EPROBE_DEFER)
				return -EPROBE_DEFER;
			dev_err(dev, "%s: thermal zone %s not found\n", __func__, tz_name);
			power_rpmsg->mtk_apu_tz = NULL;
		}
	}

	dev_set_drvdata(dev, power_rpmsg);

	strscpy(chinfo.name, rpdev->id.name, RPMSG_NAME_SIZE);
	chinfo.src = rpdev->src;
	chinfo.dst = RPMSG_ADDR_ANY;
	power_rpmsg->ept = rpmsg_create_ept(rpdev, mtk_apu_pwr_rx_callback, power_rpmsg, chinfo);
	if (!power_rpmsg->ept) {
		dev_err(dev, "failed to create ept\n");
		return -ENODEV;
	}

	return 0;
}

static void mtk_apu_pwr_rx_remove(struct rpmsg_device *rpdev)
{
	struct mtk_apu_pwr_rpmsg *power_rpmsg = dev_get_drvdata(&rpdev->dev);

	rpmsg_destroy_ept(power_rpmsg->ept);
}

static const struct of_device_id mtk_apu_pwr_rx_rpmsg_of_match[] = {
	{ .compatible = "mediatek,apupwr-rx-rpmsg", },
	{ /* end of list */ },
};
MODULE_DEVICE_TABLE(of, mtk_apu_pwr_rx_rpmsg_of_match);

static struct rpmsg_driver pwr_rx_rpmsg_drv = {
	.drv	= {
		.name	= "mtk-apu-pwr-rx-rpmsg",
		.owner = THIS_MODULE,
		.of_match_table = mtk_apu_pwr_rx_rpmsg_of_match,
	},
	.probe = mtk_apu_pwr_rx_probe,
	.remove = mtk_apu_pwr_rx_remove,
};

module_rpmsg_driver(pwr_rx_rpmsg_drv);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("MediaTek apu-rx-ipi rpmsg driver");
