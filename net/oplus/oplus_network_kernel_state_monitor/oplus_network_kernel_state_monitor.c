// SPDX-License-Identifier: GPL-2.0-only

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/suspend.h>
#include <linux/soc/qcom/qmi.h>

#define DEV_NAME		"kernel_state_monitor"
#define KSM_SERVICE_ID		0xe6	/* 230 */
#define KSM_SERVICE_VERS	1
#define KSM_INSTANCE_ID		0
#define KSM_REG_IND_REQ		1
#define KSM_STATE_IND		2
#define KSM_RESP_MAX_LEN	7
#define KSM_IND_MAX_LEN		4

#define ksm_info(line, fmt, ...) \
	pr_info("[line:%d][module:%s][%s] " fmt, line, DEV_NAME, __func__, ##__VA_ARGS__)

/* qcom_ipc_logging (not in GKI headers) */
extern void *ipc_log_context_create(int max_num_pages, const char *modname,
				    u32 feature_version);
extern int ipc_log_context_destroy(void *ctxt);

/* ---- QMI messages ------------------------------------------------------- */

struct qmi_register_indication_req_msg_v01 {
	u8 reg_kernel_state_ind_valid;
	u8 reg_kernel_state_ind;
};

struct qmi_register_indication_resp_msg_v01 {
	struct qmi_response_type_v01 resp;
};

struct qmi_kernel_state_ind_msg_v01 {
	u8 kernel_state;	/* 1 = suspending, 2 = resumed */
};

struct qmi_elem_info qmi_register_indication_req_msg_v01_ei[] = {
	{
		.data_type	= QMI_OPT_FLAG,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct qmi_register_indication_req_msg_v01,
					   reg_kernel_state_ind_valid),
	},
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x10,
		.offset		= offsetof(struct qmi_register_indication_req_msg_v01,
					   reg_kernel_state_ind),
	},
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

struct qmi_elem_info qmi_register_indication_resp_msg_v01_ei[] = {
	{
		.data_type	= QMI_STRUCT,
		.elem_len	= 1,
		.elem_size	= sizeof(struct qmi_response_type_v01),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x02,
		.offset		= offsetof(struct qmi_register_indication_resp_msg_v01, resp),
		.ei_array	= qmi_response_type_v01_ei,
	},
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

struct qmi_elem_info qmi_kernel_state_ind_msg_v01_ei[] = {
	{
		.data_type	= QMI_UNSIGNED_1_BYTE,
		.elem_len	= 1,
		.elem_size	= sizeof(u8),
		.array_type	= NO_ARRAY,
		.tlv_type	= 0x01,
		.offset		= offsetof(struct qmi_kernel_state_ind_msg_v01, kernel_state),
	},
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

/* ---- service state ------------------------------------------------------ */

struct ksm_client {
	bool connected;
	struct sockaddr_qrtr sq;
};

static struct qmi_handle *ksm_svc_handle;
static struct ksm_client *qmi_kernel_state_svc;
static u32 client_reg_kernel_state_ind;
static void *ksm_ilctxt;

static int ksm_major;
static struct class *ksm_class;

static void ksm_reg_req_handler(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
				struct qmi_txn *txn, const void *decoded)
{
	const struct qmi_register_indication_req_msg_v01 *req = decoded;
	struct qmi_register_indication_resp_msg_v01 *resp;
	int ret;

	ksm_info(116, "from [0x%x,0x%x]\n", sq->sq_node, sq->sq_port);
	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp) {
		pr_err("%s: malloc for resp failed\n", __func__);
		return;
	}

	if (!qmi_kernel_state_svc)
		qmi_kernel_state_svc = kmalloc(sizeof(*qmi_kernel_state_svc), GFP_KERNEL);
	if (!qmi_kernel_state_svc) {
		pr_err("%s: Failed to allocate svc\n", __func__);
	} else {
		if (!qmi_kernel_state_svc->connected) {
			qmi_kernel_state_svc->sq = *sq;
			qmi_kernel_state_svc->connected = true;
		}
		if (req->reg_kernel_state_ind_valid) {
			ksm_info(146, "recv register_indication_req: reg_kernel_state_ind_valid: %d, reg_kernel_state_ind: %d\n",
				 req->reg_kernel_state_ind_valid,
				 req->reg_kernel_state_ind);
			client_reg_kernel_state_ind = req->reg_kernel_state_ind;
		} else {
			pr_err("%s: reg_kernel_state_ind invalid\n", __func__);
		}
	}

	resp->resp.result = QMI_RESULT_SUCCESS_V01;
	resp->resp.error = QMI_ERR_NONE_V01;
	ret = qmi_send_response(ksm_svc_handle, sq, txn, KSM_REG_IND_REQ,
				KSM_RESP_MAX_LEN,
				qmi_register_indication_resp_msg_v01_ei, resp);
	if (ret < 0)
		pr_err("%s: send_resp failed - rc %d\n", __func__, ret);
	else
		ksm_info(166, "send resp: %d\n", ret);
	kfree(resp);
}

static void qmi_vs_qmi_bye_cb(struct qmi_handle *qmi, unsigned int node)
{
	if (qmi != ksm_svc_handle) {
		pr_err("%s: handle mismatch\n", __func__);
		return;
	}
	ksm_info(179, "enter\n");
	if (qmi_kernel_state_svc) {
		ksm_info(184, "set client connected false\n");
		qmi_kernel_state_svc->connected = false;
	}
}

static const struct qmi_ops server_ops = {
	.bye = qmi_vs_qmi_bye_cb,
};

static const struct qmi_msg_handler qmi_ksm_handlers[] = {
	{
		.type		= QMI_REQUEST,
		.msg_id		= KSM_REG_IND_REQ,
		.ei		= qmi_register_indication_req_msg_v01_ei,
		.decoded_size	= sizeof(struct qmi_register_indication_req_msg_v01),
		.fn		= ksm_reg_req_handler,
	},
	{}
};

/* ---- PM notifier -------------------------------------------------------- */

static int kernel_monitor_state_pm_callback(struct notifier_block *nb,
					    unsigned long event, void *unused)
{
	struct qmi_kernel_state_ind_msg_v01 ind;
	int ret;

	if (event == PM_SUSPEND_PREPARE)
		ind.kernel_state = 1;
	else if (event == PM_POST_SUSPEND)
		ind.kernel_state = 2;
	else
		return NOTIFY_DONE;
	if (!qmi_kernel_state_svc || !client_reg_kernel_state_ind)
		return NOTIFY_DONE;

	ret = qmi_send_indication(ksm_svc_handle, &qmi_kernel_state_svc->sq,
				  KSM_STATE_IND, KSM_IND_MAX_LEN,
				  qmi_kernel_state_ind_msg_v01_ei, &ind);
	if (ret < 0)
		pr_err("%s: send_resp failed - rc %d\n",
		       "trigger_send_kernel_state_indication", ret);
	return NOTIFY_DONE;
}

static struct notifier_block kernel_state_monitor_pm_notifier = {
	.notifier_call	= kernel_monitor_state_pm_callback,
	.priority	= 10,
};

/* ---- platform driver ---------------------------------------------------- */

static int start_kernel_state_monitor_service(void)
{
	int ret;

	ksm_info(217, "enter\n");
	ksm_ilctxt = ipc_log_context_create(2, "ksm_svc", 0);
	if (!ksm_ilctxt)
		pr_err("%s: Unable to create ksm_svc logging context\n", __func__);

	ksm_svc_handle = kzalloc(sizeof(*ksm_svc_handle), GFP_KERNEL);
	if (!ksm_svc_handle) {
		pr_err("%s: Error kzalloc for qmi handle\n", __func__);
		return -ENOMEM;
	}
	ret = qmi_handle_init(ksm_svc_handle, 0x200, &server_ops, qmi_ksm_handlers);
	if (ret < 0) {
		pr_err("%s: Create qmi handle failed: %d\n", __func__, ret);
		goto err_free;
	}
	ret = qmi_add_server(ksm_svc_handle, KSM_SERVICE_ID, KSM_SERVICE_VERS,
			     KSM_INSTANCE_ID);
	if (ret < 0) {
		pr_err("%s: qmi add server failed: %d\n", __func__, ret);
		qmi_handle_release(ksm_svc_handle);
		goto err_free;
	}
	ksm_info(250, "Successfully\n");
	return 0;

err_free:
	kfree(ksm_svc_handle);
	ksm_svc_handle = NULL;
	return ret;
}

static int kernel_state_monitor_plat_probe(struct platform_device *pdev)
{
	int ret;

	ksm_info(282, "enter\n");
	if (!pdev->dev.of_node)
		return 0;
	ret = start_kernel_state_monitor_service();
	if (ret)
		pr_err("%s fail", __func__);
	return ret;
}

static void kernel_state_monitor_plat_remove(struct platform_device *pdev)
{
	if (ksm_svc_handle) {
		qmi_handle_release(ksm_svc_handle);
		kfree(ksm_svc_handle);
		ksm_svc_handle = NULL;
	}
	kfree(qmi_kernel_state_svc);
	qmi_kernel_state_svc = NULL;
	client_reg_kernel_state_ind = 0;
	if (ksm_ilctxt) {
		ipc_log_context_destroy(ksm_ilctxt);
		ksm_ilctxt = NULL;
	}
}

static const struct of_device_id kernel_state_monitor_match_table[] = {
	{ .compatible = "oplus,kernel_state_monitor" },
	{}
};
MODULE_DEVICE_TABLE(of, kernel_state_monitor_match_table);

static struct platform_driver kernel_state_monitor_plat_driver = {
	.probe	= kernel_state_monitor_plat_probe,
	.remove	= kernel_state_monitor_plat_remove,
	.driver	= {
		.name		= DEV_NAME,
		.owner		= THIS_MODULE,
		.of_match_table	= kernel_state_monitor_match_table,
	},
};

/* ---- no-op char device -------------------------------------------------- */

static ssize_t kernel_state_monitor_read(struct file *f, char __user *buf,
					 size_t len, loff_t *off)
{
	return 0;
}

static ssize_t kernel_state_monitor_write(struct file *f, const char __user *buf,
					  size_t len, loff_t *off)
{
	return 0;
}

static int kernel_state_monitor_open(struct inode *inode, struct file *f)
{
	return 0;
}

static const struct file_operations kernel_state_monitor_dev_fops = {
	.owner	= THIS_MODULE,
	.read	= kernel_state_monitor_read,
	.write	= kernel_state_monitor_write,
	.open	= kernel_state_monitor_open,
};

static int __init kernel_state_monitor_plat_init(void)
{
	struct device *dev;
	int ret;

	ksm_info(344, "enter\n");
	ret = register_pm_notifier(&kernel_state_monitor_pm_notifier);
	if (ret) {
		pr_err("[%s] failed to register PM notifier\n", __func__);
		return ret;
	}
	ret = platform_driver_register(&kernel_state_monitor_plat_driver);
	if (ret) {
		pr_err("%s failed to register platform driver\n", __func__);
		goto err_pm;
	}
	ksm_major = register_chrdev(0, DEV_NAME, &kernel_state_monitor_dev_fops);
	if (ksm_major < 0) {
		pr_err("%s failed to allocate char dev\n", __func__);
		ret = ksm_major;
		goto err_drv;
	}
	ksm_class = class_create(DEV_NAME);
	if (IS_ERR(ksm_class)) {
		pr_err("%s coudn't create class\n", __func__);
		ret = PTR_ERR(ksm_class);
		goto err_chrdev;
	}
	dev = device_create(ksm_class, NULL, MKDEV(ksm_major, 0), NULL, DEV_NAME);
	if (IS_ERR(dev)) {
		pr_err("%s failed to create device\n", __func__);
		ret = PTR_ERR(dev);
		goto err_class;
	}
	ksm_info(381, "Complete\n");
	return 0;

err_class:
	class_destroy(ksm_class);
err_chrdev:
	unregister_chrdev(ksm_major, DEV_NAME);
err_drv:
	platform_driver_unregister(&kernel_state_monitor_plat_driver);
err_pm:
	unregister_pm_notifier(&kernel_state_monitor_pm_notifier);
	return ret;
}

static void __exit kernel_state_monitor_plat_exit(void)
{
	device_destroy(ksm_class, MKDEV(ksm_major, 0));
	class_destroy(ksm_class);
	unregister_chrdev(ksm_major, DEV_NAME);
	platform_driver_unregister(&kernel_state_monitor_plat_driver);
	unregister_pm_notifier(&kernel_state_monitor_pm_notifier);
}

module_init(kernel_state_monitor_plat_init);
module_exit(kernel_state_monitor_plat_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("Add driver used kernel send indication to qmi client");
