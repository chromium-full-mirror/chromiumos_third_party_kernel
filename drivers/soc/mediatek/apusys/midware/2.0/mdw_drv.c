// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2021 MediaTek Inc.
 */

#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/of_device.h>
#include <linux/types.h>
#include <linux/dma-direct.h>
#include <linux/rpmsg.h>
#include <asm/barrier.h>

#include "mdw_cmd.h"
#include "mdw_mem.h"
#include "mdw_mem_pool.h"
#include "mdw_ext_export.h"
#include "mdw_trace.h"
#include "mdw_mem_drv.h"

#define APUSYS_DEV_NAME "apusys"

struct mdw_device *mdw_dev;
static struct dentry *g_dbg_root;
static atomic_t g_inited;
static void (*g_update_power_dtime)(int dtime);

static void mdw_drv_priv_delete(struct kref *ref)
{
	struct mdw_fpriv *mpriv =
			container_of(ref, struct mdw_fpriv, ref);

	mdw_flw_debug("mpriv(0x%llx) free\n", (uint64_t)mpriv);
	mdw_dev_session_delete(mpriv);
	kfree(mpriv);
}

static void mdw_drv_priv_get(struct mdw_fpriv *mpriv)
{
	mdw_flw_debug("mpriv(0x%llx) ref(%u)\n",
		(uint64_t) mpriv, kref_read(&mpriv->ref));
	kref_get(&mpriv->ref);
}

static void mdw_drv_priv_put(struct mdw_fpriv *mpriv)
{
	mdw_flw_debug("mpriv(0x%llx) ref(%u)\n",
		(uint64_t) mpriv, kref_read(&mpriv->ref));
	kref_put(&mpriv->ref, mdw_drv_priv_delete);
}

static int mdw_drv_open(struct inode *inode, struct file *filp)
{
	struct mdw_device *mdev;
	struct mdw_fpriv *mpriv = NULL;
	int ret = 0;

	mdw_trace_begin("apumdw:drv_open");
	/* Pairs with smp_store_release() in mdw_rpmsg_probe(). */
	mdev = smp_load_acquire(&mdw_dev);
	if (!mdev) {
		pr_info("apusys/mdw: apu mdw no dev\n");
		return -ENODEV;
	}

	/* Pairs with smp_store_release() in mdw_rv_dev_init_func(). */
	if (!smp_load_acquire(&mdev->inited)) {
		mdw_drv_warn("apu mdw dev not init");
		return -EBUSY;
	}

	mpriv = kzalloc(sizeof(*mpriv), GFP_KERNEL);
	if (!mpriv)
		return -ENOMEM;

	mpriv->mdev = mdev;
	filp->private_data = mpriv;
	atomic_set(&mpriv->active, 1);
	mutex_init(&mpriv->mtx);
	mutex_init(&mpriv->invokes_mtx);
	INIT_LIST_HEAD(&mpriv->invokes);
	atomic_set(&mpriv->active_cmds, 0);
	idr_init(&mpriv->cmds);
	INIT_LIST_HEAD(&mpriv->cmds_list);
	atomic_set(&mpriv->exec_seqno, 0);

	mpriv->get = mdw_drv_priv_get;
	mpriv->put = mdw_drv_priv_put;
	kref_init(&mpriv->ref);

	if (!atomic_read(&g_inited)) {
		ret = mdev->plat_funcs->sw_init(mdev);
		if (ret) {
			mdw_drv_err("mdw sw init fail(%d)\n", ret);
			goto put_mpriv;
		}
		atomic_inc(&g_inited);
	}

	ret = mdw_mem_pool_create(mpriv, &mpriv->cmd_buf_pool,
		MDW_MEM_TYPE_MAIN, MDW_MEM_POOL_CHUNK_SIZE,
		MDW_DEFAULT_ALIGN, F_MDW_MEM_32BIT);
	if (ret) {
		mdw_drv_err("mdw create mem pool fail ret(%d)\n", ret);
		goto put_mpriv;
	}

	mdw_dev_session_create(mpriv);
	mdw_flw_debug("mpriv(0x%lx)\n", (unsigned long)mpriv);
	mdw_trace_end();
	goto out;

put_mpriv:
	mpriv->put(mpriv);
out:
	return ret;
}

static int mdw_drv_close(struct inode *inode, struct file *filp)
{
	struct mdw_fpriv *mpriv = NULL;

	mpriv = filp->private_data;
	mdw_flw_debug("mpriv(0x%llx)\n", (uint64_t)mpriv);
	mutex_lock(&mpriv->mtx);
	atomic_set(&mpriv->active, 0);
	mpriv->mdev->plat_funcs->release_cmd(mpriv);
	mdw_mem_pool_destroy(&mpriv->cmd_buf_pool);
	mutex_unlock(&mpriv->mtx);
	mpriv->put(mpriv);

	return 0;
}

static const struct file_operations mdw_fops = {
	.owner = THIS_MODULE,
	.open = mdw_drv_open,
	.release = mdw_drv_close,
	.unlocked_ioctl = mdw_ioctl,
	.compat_ioctl = mdw_ioctl,
};

static struct miscdevice mdw_misc_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = MDW_NAME,
	.fops = &mdw_fops,
};

void mtk_apu_init_mdw_dtime_setting(void (*update_power_dtime)(int dtime))
{
	g_update_power_dtime = update_power_dtime;
}
EXPORT_SYMBOL_NS(mtk_apu_init_mdw_dtime_setting, MTK_APU_MDW);

static int mdw_rpmsg_probe(struct rpmsg_device *rpdev)
{
	struct device *dev = &rpdev->dev;
	struct mdw_device *mdev = NULL;
	int ret = 0;

	pr_info("%s +\n", __func__);

	if (mdw_dev) {
		pr_info("%s already probe\n", __func__);
		return -EBUSY;
	}
	mdev = kzalloc(sizeof(*mdev), GFP_KERNEL);
	if (!mdev)
		return -ENOMEM;

	/* get parameter from dts */
	of_property_read_u32(rpdev->dev.of_node, "version", &mdev->mdw_ver);
	of_property_read_u32(rpdev->dev.of_node, "dsp_mask", &mdev->dsp_mask);
	of_property_read_u32(rpdev->dev.of_node, "dla_mask", &mdev->dla_mask);
	of_property_read_u32(rpdev->dev.of_node, "dma_mask", &mdev->dma_mask);

	mdev->driver_type = MDW_DRIVER_TYPE_RPMSG;
	mdev->rpdev = rpdev;
	mdev->misc_dev = &mdw_misc_dev;
	dev_set_drvdata(dev, mdev);

	ret = mdw_mem_init(mdev);
	if (ret)
		goto delete_mdw_dev;

	ret = mdw_sysfs_init(mdev);
	if (ret)
		goto deinit_mem;

	mdw_cmd_history_init(mdev);
	mdev->support_power_fast_on_off = true;
	mdev->power_state = MDW_APU_POWER_OFF;
	mdev->update_power_dtime = g_update_power_dtime;

	ret = mdw_dev_init(dev, mdev);
	if (ret)
		goto deinit_sysfs;

	mdw_dbg_init(mdev, g_dbg_root);

	/*
	 * Pairs with smp_load_acquire() in mdw_drv_open(), mdw_ext_open(),
	 * apusys_{un,}register_device(), and mdw_sysfs_get_dev().
	 */
	smp_store_release(&mdw_dev, mdev);

	pr_info("%s -\n", __func__);

	goto out;

deinit_sysfs:
	mdw_sysfs_deinit(mdev);
deinit_mem:
	mdw_mem_deinit(mdev);
delete_mdw_dev:
	kfree(mdev);
out:
	return ret;
}

static void create_dbg_root(void)
{
	g_dbg_root = debugfs_create_dir(APUSYS_DEV_NAME, NULL);

	/* check dbg root create status */
	if (IS_ERR_OR_NULL(g_dbg_root))
		pr_info("failed to create debug dir.\n");
}

static void destroy_dbg_root(void)
{
	debugfs_remove_recursive(g_dbg_root);
}

static const struct of_device_id mdw_rpmsg_of_match[] = {
	{ .compatible = "mediatek,apu-mdw-rpmsg-v2", .data = &rv_plat_drv_v2 },
	{ .compatible = "mediatek,apu-mdw-rpmsg-v3", .data = &rv_plat_drv_v3 },
	{ .compatible = "mediatek,apu-mdw-rpmsg-v4", .data = &rv_plat_drv_v4 },
	{ .compatible = "mediatek,apu-mdw-rpmsg-v5", .data = &rv_plat_drv_v4 },
	{ },
};

/*
 * The /dev/apusys misc device, exported fences, and debugfs entries reference
 * mdw_dev without reference counting, and the underlying APU remoteproc does
 * not support unbind or module removal once secure memory protection is set up.
 * Disallow unbind and module removal so mdw_dev remains valid for the lifetime
 * of the driver.
 */
static struct rpmsg_driver mdw_rpmsg_driver = {
	.drv = {
		.name = "apu-mdw-rpmsg",
		.owner = THIS_MODULE,
		.suppress_bind_attrs = true,
		.of_match_table = of_match_ptr(mdw_rpmsg_of_match),
	},
	.probe = mdw_rpmsg_probe,
};

//----------------------------------------
static int __init mdw_init(void)
{
	int ret = 0;

	create_dbg_root();

	// if (!mdw_pwr_check()) {
	//	pr_info("apusys mdw disable\n");
	//	return -ENODEV;
	// }

	pr_info("%s register mdw_mem...\n", __func__);
	ret = apumem_init();
	if (ret) {
		pr_info("failed to register apu mdw mem driver\n");
		goto destroy_dbg;
	}

	pr_info("%s register misc...\n", __func__);
	ret = misc_register(&mdw_misc_dev);
	if (ret) {
		pr_info("failed to register apu mdw misc driver\n");
		goto exit_apumem;
	}

	/* init apu ext function */
	ret = mdw_ext_init();
	if (ret) {
		pr_info("failed to do ext init\n");
		goto unregister_misc_dev;
	}

	pr_info("%s register rpmsg...\n", __func__);
	ret = register_rpmsg_driver(&mdw_rpmsg_driver);
	if (ret) {
		pr_info("failed to register apu mdw rpmsg driver\n");
		goto deinit_ext;
	}

	pr_info("%s init done\n", __func__);
	return 0;

deinit_ext:
	mdw_ext_deinit();
unregister_misc_dev:
	misc_deregister(&mdw_misc_dev);
exit_apumem:
	apumem_exit();
destroy_dbg:
	destroy_dbg_root();
	return ret;
}

module_init(mdw_init);
MODULE_DESCRIPTION("APU Middleware Driver");
MODULE_LICENSE("GPL");
