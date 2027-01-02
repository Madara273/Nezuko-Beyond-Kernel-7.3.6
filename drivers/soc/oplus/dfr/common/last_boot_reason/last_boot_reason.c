/* SPDX-License-Identifier: GPL-2.0-only */
/*===========================================================================
#  Copyright (c) 2021, OPLUS Technologies Inc. All rights reserved.
===========================================================================

                              EDIT HISTORY

 when       who        what, where, why
 --------   ---        ----------------------------------------------------------
 10/18/21   Tongyang.Xu   Created file
=============================================================================
* Description:     last_boot_reason Kernel Driver
*
* Version   : 1.0
===========================================================================*/
#include <linux/version.h>
#include "last_boot_reason.h"
#if LINUX_VERSION_CODE > KERNEL_VERSION(6, 1, 0)
#include <linux/blkdev.h>
#endif

#define LAST_BOOT_REASON_MAX_SIZE 512

#define LAST_BOOT_REASON_PRINTK(a, arg...)\
    do{\
         printk("[Last_Boot_Reason]: " a, ##arg);\
    }while(0)

#define BUF_SIZE 512
#define TARGET_DEV_BLOCK "/dev/block/by-name/oplusreserve1"
#define OPLUS_RESERVE1_SHUDOWN_KERNEL_UFS_START              (1180 * 4096 + 2048)
#define OPLUS_RESERVE1_SHUDOWN_KERNEL_EMMC_START              (9076 * 512 + 512)
#define SHUTDOWN_KERNEL_MAGIC "KERNEL_SHD:"

bool ufs_flag = true;

char global_buffer[LAST_BOOT_REASON_MAX_SIZE] = {0};
static bool shutdown_recorder_enable = false;
extern void *return_address(unsigned int);
int format_buf(char *buf, size_t size, const char *fmt, ...)
{
    va_list args;
    int r;

    va_start(args, fmt);
    r = vscnprintf(buf, size, "%pS\n", args);
    va_end(args);

    return r;
}

void set_device_type_for_mmc(void)
{

    ufs_flag = false;

}

EXPORT_SYMBOL(set_device_type_for_mmc);

/*
 * The page cache of a block device has no ->write_begin() any more, so
 * generic_perform_write() cannot be used on it. Write through the file of
 * the partition, which also flushes the data to the disk.
 */
static ssize_t oplus_bdev_write(struct file *bdev_file, void *buf, size_t len, loff_t pos)
{
	struct kvec iov = {.iov_base = buf, .iov_len = len};
	struct iov_iter iter;
	struct kiocb kiocb;

	iov_iter_kvec(&iter, ITER_SOURCE, &iov, 1, len);
	init_sync_kiocb(&kiocb, bdev_file);
	kiocb.ki_pos = pos;
	kiocb.ki_flags |= IOCB_DSYNC;

	return bdev_file->f_op->write_iter(&kiocb, &iter);
}

/*this callback will print stackframe, task name, module name,to partition*/
static int reboot_callback_func(struct notifier_block *nb,
                  unsigned long mode, void *cmd)

/* mode is SYS_RESTART/SYS_HALT/SYS_POWER_OFF
   cmd is from  kernel_restart input parameter buffer 
*/
{
    void *call = NULL;
    uint8_t i = 0;
    char write_buf[BUF_SIZE] = {0};
    char *ptr = write_buf;
    int len = 0, total_len = 0;
    ssize_t ret;
    struct file *bdev_file;

    /*init trigger shutdown/reboot, don't record the kernel dumpstack*/
    if (current->pid == 1) {
        return 0;
    }

    len = scnprintf(ptr, sizeof(write_buf), ((current->mm)?"%s\n%d:%s\n":"%s\n%d:[%s]\n"), SHUTDOWN_KERNEL_MAGIC, current->pid, current->comm);
    total_len = len;
    ptr = write_buf + total_len;

    while ((call = return_address(i)) != NULL) {
        len = format_buf(ptr, sizeof(write_buf)-total_len, "%pS\n", call);
        total_len += len;
        /*buf is full*/
        if (total_len > BUF_SIZE  - 1) {
            break;
        }
        i++;
        ptr = write_buf + total_len;
    }

    bdev_file = bdev_file_open_by_path(TARGET_DEV_BLOCK, BLK_OPEN_READ | BLK_OPEN_WRITE, NULL, NULL);
    if (IS_ERR(bdev_file)) {
        pr_err("Failed to get dev block\n");
        return -1;
    }

    ret = oplus_bdev_write(bdev_file, write_buf, total_len, ufs_flag ?
            OPLUS_RESERVE1_SHUDOWN_KERNEL_UFS_START : OPLUS_RESERVE1_SHUDOWN_KERNEL_EMMC_START);
    fput(bdev_file);
    pr_err("Write back size %zd\n", ret);
    if (ret <= 0)
        return 1;

    /*pr_err("[oem] buf is %s",write_buf);
    dump_stack();
    panic("reboot_callback_func 2");*/
    return 0;
}

static ssize_t last_boot_reason_write(struct file *file, const char __user *buf,
        size_t count,loff_t *off)
{
    if (count >= LAST_BOOT_REASON_MAX_SIZE) {
       count = LAST_BOOT_REASON_MAX_SIZE - 1;
    }

    if (copy_from_user(global_buffer, buf, count)) {
        LAST_BOOT_REASON_PRINTK("%s: read proc input error.\n", __func__);
        return count;
    }

    return count;
}

static ssize_t last_boot_reason_read(struct file *file, char __user *buf,
        size_t count,loff_t *off)
{
    char page[512] = {0};
    int len = 0;

    len = snprintf(page, sizeof(page), "%s\n", global_buffer);
    if (len < 0)
        return -EINVAL;
    if (len >= sizeof(page))
        len = sizeof(page) - 1;

    if (*off >= len)
        return 0;

    len -= *off;

    size_t to_copy = min(count, (size_t)len);
    if (copy_to_user(buf, page + *off, to_copy))
        return -EFAULT;

    *off += to_copy;
    return to_copy;
}

static struct notifier_block monitor_reboot_nb = {
    .notifier_call = reboot_callback_func,
};
static ssize_t shutdown_recorder_trigger(struct file *filp, const char *ubuf, size_t cnt, loff_t *data)
{
    char buf[64];
    int val = 0;
    int ret = 0;

    if (cnt >= sizeof(buf)) {
        return -EINVAL;
    }
    if (copy_from_user(&buf, ubuf, cnt)) {
        return -EFAULT;
    }

    buf[cnt] = 0;
    ret = kstrtoint(buf, 0, (int *)&val);

    if (ret < 0) {
        return ret;
    }

    if ((!!val) && (shutdown_recorder_enable == false)) {
        pr_info("shutdown_recorder enable");
        ret = register_reboot_notifier(&monitor_reboot_nb);
        if (ret) {
            pr_err("shtdown_recorder register_reboot_notifier fail");
        }
        else {
            pr_info("shutdown_recorder register_reboot_notifier success");
            shutdown_recorder_enable = true;
        }
    }
    else if ((!val) && (shutdown_recorder_enable == true)) {
        pr_info("shutdown_recorder disable");
        ret = unregister_reboot_notifier(&monitor_reboot_nb);
        if (ret) {
            pr_err("shutdown_recorder unregister_reboot_notifier fail");
        }
        else {
            pr_info("shutdown_recorder unregister_reboot_notifier success");
            shutdown_recorder_enable = false;
        }
    }
    return cnt;
}
static ssize_t shutdown_recorder_show(struct file *file, char __user *buf,
        size_t count,loff_t *off)
{
    char page[64] = {0};
    int len = 0;

    len = sprintf(&page[len], "=== shutdown_recorder_enable:%d ===\n", shutdown_recorder_enable);
    if(len > *off)
        len -= *off;
    else
        len = 0;

    if(copy_to_user(buf,page,(len < count ? len : count))){
       return -EFAULT;
    }
    *off += len < count ? len : count;
    return (len < count ? len : count);
}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0))
    static const struct proc_ops last_boot_reason_fops = {
    .proc_read = last_boot_reason_read,
    .proc_write = last_boot_reason_write,
    .proc_lseek = seq_lseek,
     };
    static const struct proc_ops shutdown_recorder_fops = {
    .proc_read = shutdown_recorder_show,
    .proc_write = shutdown_recorder_trigger,
    .proc_lseek = seq_lseek,
     };
#else
    struct file_operations last_boot_reason_fops = {
    .write       = last_boot_reason_write,
    .read        = last_boot_reason_read,
     };
    struct file_operations shutdown_recorder_fops = {
    .write       = shutdown_recorder_trigger,
    .read        = shutdown_recorder_show,
    };
#endif

int __init init_last_boot_reason(void)
{
    struct proc_dir_entry *pe;

    LAST_BOOT_REASON_PRINTK("last_boot_reason init\n");

    pe = proc_create("last_boot_reason", 0666, NULL, &last_boot_reason_fops);
    if (!pe) {
        LAST_BOOT_REASON_PRINTK("Failed to register last_boot_reason interface\n");
        return -ENOMEM;
    }

    pe = proc_create("shutdown_recorder", 0664, NULL, &shutdown_recorder_fops);
    if (!pe) {
        LAST_BOOT_REASON_PRINTK("shutdown_recorder :Failed to register shutdown_recorder interface\n");
        return -ENOMEM;
    }

    return 0;
}

late_initcall(init_last_boot_reason);

#if IS_MODULE(CONFIG_OPLUS_FEATURE_SHUTDOWN_DETECT)
MODULE_IMPORT_NS("VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");
#endif
MODULE_DESCRIPTION("OPLUS last boot reason");
MODULE_LICENSE("GPL v2");

