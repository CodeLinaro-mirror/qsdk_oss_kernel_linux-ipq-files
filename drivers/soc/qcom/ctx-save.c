// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023, Qualcomm Innovation Center, Inc. All rights reserved.
*/
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/utsname.h>
#include <linux/sizes.h>
#include <soc/qcom/ctx-save.h>
#include <linux/spinlock.h>
#include <linux/pfn.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/mhi.h>
#include <linux/fs.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/init.h>
#include <uapi/linux/major.h>
#include <linux/highmem.h>
#include <linux/ioctl.h>
#include <linux/blkdev.h>
#include <linux/panic_notifier.h>
#include <linux/io.h>
#include <linux/of_reserved_mem.h>
#include <linux/of_address.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/vmstat.h>

/* Separate timeouts for different phases of minidump collection */
#define MINIDUMP_OPEN_TIMEOUT_MSECS	20000  /* 20s for userspace to open device */
#define MINIDUMP_COMPLETE_TIMEOUT_MSECS	60000  /* 60s total for complete operation */
#define CRASHDUMP_PAGE_SIZE	(512 * SZ_1K)
typedef struct ctx_save_tlv_msg {
	unsigned char *msg_buffer;
	unsigned char *cur_msg_buffer_pos;
	unsigned int len;
	spinlock_t spinlock;
	bool is_panic;
} ctx_save_tlv_msg_t;

struct minidump_tlv_info {
	uint64_t start;
	uint64_t size;
	enum minidump_crash_type crashtype;	/* stores crashtype when the tlv */
						/*  to be dumped */
} __packed;
#ifdef CONFIG_QCA_MINIDUMP
/* Metadata List for bookkeeping and managing entries and invalidation of
* TLVs into the global crashdump buffer and the Metadata text file
*/
struct minidump_metadata_list {
	struct list_head list;	/*kernel's list structure*/
	unsigned long va;		/* Virtual address of TLV. Set to 0 if invalid*/
	unsigned long pa;       /*Physical address of TLV segment*/
	unsigned long modinfo_offset;  /* Offset associated with the entry for
					* module information in Metadata text file
					*/
	unsigned long size; /*size associated with TLV entry */
	unsigned char *tlv_offset;     /* Offset associated with the TLV entry in
					* the crashdump buffer
					*/
	unsigned long mmuinfo_offset;  /* Offset associated with the entry for
					* mmu information in MMU Metadata text file
					*/
	unsigned char type;
	char *name;  /* Name associated with the TLV */
	enum minidump_crash_type crashtype;	/* crashtype stores that info on what crash the */
						/* tlv to be dumped */
};
#endif /* CONFIG_QCA_MINIDUMP */

ctx_save_tlv_msg_t tlv_msg;
u32 minidump_version_lvl;
static phys_addr_t tmel_dump_addr;

/**
 * struct ctx_save_platform_data - Platform-specific configuration data
 * @tmel_buffer_size: Size of TMEL buffer
 * @tmel_log_buffer_reg_addr: Register address for TMEL buffer
 * @tlv_buffer_size: Size of TLV buffer
 * @tlv_buffer_addr: IMEM address for TLV buffer
 * @regsave_size: Size of register save buffer
 */
struct ctx_save_platform_data {
	u32 tmel_buffer_size;
	u32 tmel_log_buffer_reg_addr;
	u32 tlv_buffer_size;
	u32 tlv_buffer_addr;
	u32 regsave_size;
};

#ifdef CONFIG_QCA_MINIDUMP
struct minidump_metadata {
	char mod_log[METADATA_FILE_SZ];
	unsigned long mod_log_len;
	unsigned long cur_modinfo_offset;
	char mmu_log[MMU_FILE_SZ];
	unsigned long mmu_log_len;
	unsigned long cur_mmuinfo_offset;
};

struct minidump2mem_metadata {
	struct reserved_mem *rsvd_mem;
	struct delayed_work work;
	struct class *dev_class;
	struct mutex dev_lock;
	unsigned int max_dump_sz;
	int dev_major_no;
	unsigned char *rsvd_mem_ptr;
};

struct minidump_metadata_list metadata_list;
struct minidump_metadata minidump_meta_info;
struct minidump2mem_metadata dump2mem_info;

/* Crash type statistics - dynamic list for tracking combinations */
struct crashtype_stat_entry {
	enum minidump_crash_type crashtype;
	int count;
	struct list_head list;
};

static LIST_HEAD(crashtype_stats_list);
static DEFINE_SPINLOCK(crashtype_stats_lock);

/**
 * crashtype_stat_lookup - Find or create statistics entry
 * @crashtype: The crash type to look up
 *
 * Caller must hold crashtype_stats_lock.
 *
 * Return: Pointer to entry, or NULL on allocation failure
 */
static struct crashtype_stat_entry *
crashtype_stat_lookup(enum minidump_crash_type crashtype)
{
	struct crashtype_stat_entry *entry;

	/* Search for existing entry */
	list_for_each_entry(entry, &crashtype_stats_list, list) {
		if (entry->crashtype == crashtype)
			return entry;
	}

	/* Create new entry if not found */
	entry = kmalloc(sizeof(*entry), GFP_ATOMIC);
	if (entry) {
		entry->crashtype = crashtype;
		entry->count = 0;
		list_add_tail(&entry->list, &crashtype_stats_list);
	}

	return entry;
}

/*
 * Update crash type statistics
 */
static void minidump_update_crashtype_stats(enum minidump_crash_type crashtype,
					    bool is_add)
{
	struct crashtype_stat_entry *entry;
	unsigned long flags;
	int value = is_add ? 1 : -1;

	spin_lock_irqsave(&crashtype_stats_lock, flags);
	entry = crashtype_stat_lookup(crashtype);
	if (entry)
		entry->count += value;
	spin_unlock_irqrestore(&crashtype_stats_lock, flags);
}

/*
 * Format crash type statistics for error messages
 * Shows all crashtype combinations that have been used
 */
static void minidump_format_crashtype_stats(char *buf, size_t buf_size)
{
	struct crashtype_stat_entry *entry;
	int offset = 0;
	unsigned long flags;

	spin_lock_irqsave(&crashtype_stats_lock, flags);

	list_for_each_entry(entry, &crashtype_stats_list, list) {
		offset += snprintf(buf + offset, buf_size - offset,
				   "%s0x%x: %d",
				   offset > 0 ? ", " : "",
				   entry->crashtype,
				   entry->count);
		if (offset >= buf_size)
			break;
	}

	spin_unlock_irqrestore(&crashtype_stats_lock, flags);
}

static const struct file_operations minidump2mem_ops;
static const struct file_operations mini_dump_ops;
static struct class *dump_class;
static int dump_major;
static int minidump_modules_count;
static void __iomem *imem_base_add;
static void __iomem *tz_diag_addr_va;
static void __iomem *smem_base_addr;
static u64 smem_size;
static u64 imem_size;
enum minidump_crash_type minidump_type = MINIDUMP_CRASH_TYPE_LIVEDUMP;
DECLARE_COMPLETION(minidump_open_complete);
DECLARE_COMPLETION(minidump_complete);
DEFINE_MUTEX(g_minidump_lock);

/* struct to store physical address and
 *  size of crashdump segments for live minidump
 *  capture
 *
 * @param:
 *   node - struct obj for kernel list
 *   addr - virtual address of dump segment
 *   size - size of dump segemnt
 *   needs_staging_buf - true if addr is from a hardened-usercopy restricted
 *			 slab cache (e.g. task_struct) and must be staged
 *			 through a plain kmalloc buffer before copy_to_user()
 *   meta_node - metadata list node this segment was built from, used to
 *		 re-validate the segment before read
 *   meta_size - meta_node->size at open time, to detect slot reuse
 */
struct dump_segment {
    struct list_head node;
    unsigned long addr;
    size_t size;
    char *name;
    bool needs_staging_buf;
    struct minidump_metadata_list *meta_node;
    unsigned long meta_size;
};

/* struct to store metadata info for
 *  preparing crashdump segemnts for
 *  live minidump capture.
 *
 * @param:
 *   total_size - total size of dumps
 *   num_seg - total number of dump segments
 *   dump_seg - number of segments to dump based on crash
 *   flag - size of dump segment
 *   type - array to store 'type' of dump segments
 *   seg_size - array to store segment size of
 *   dump segments
 *   phy_addr - array to store physical address of
 *   dump segments
 */
struct mini_hdr {
    int total_size;
    int num_seg;
    int dump_seg_num;
    int flag;
    unsigned char *type;
    int *seg_size;
    unsigned long *phy_addr;
};

/* struct to store device file info for /dev/minidump
 *
 *  @param:
 *   name - name of device node
 *   fops - struct obj for file operations
 *   fmode - file modes
 *   hdr - struct obj for metadata info
 *   dump_segments - struct obj for dump segment list
 */
struct dumpdev {
    const char *name;
    const struct file_operations *fops;
    fmode_t fmode;
    struct mini_hdr hdr;
    struct list_head dump_segments;
} minidump = {"minidump", &mini_dump_ops, FMODE_UNSIGNED_OFFSET | BLK_OPEN_EXCL};

#define MINIDUMP_IOCTL_MAGIC    'm'
#define MINIDUMP_IOCTL_PREPARE_HDR _IOR(MINIDUMP_IOCTL_MAGIC, 0, int)
#define MINIDUMP_IOCTL_PREPARE_SEG _IOR(MINIDUMP_IOCTL_MAGIC, 1, int)
#define MINIDUMP_IOCTL_PREPARE_TYP _IOR(MINIDUMP_IOCTL_MAGIC, 2, int)
#define MINIDUMP_IOCTL_PREPARE_PHY _IOR(MINIDUMP_IOCTL_MAGIC, 3, int)
#define IPQ_TZLOG_DIAG_OFFSET 0x720

#define REPLACE 1
#define APPEND 0
extern void minidump_get_pgd_info(uint64_t *pt_start, uint64_t *pt_len);
extern void minidump_get_linux_buf_info(uint64_t *plinux_buf, uint64_t *plinux_buf_len);
extern void minidump_get_log_buf_info(uint64_t *plog_buf, uint64_t *plog_buf_len);

#if IS_ENABLED(CONFIG_RPMSG_QCOM_GLINK)
extern void minidump_get_glinkintr(uint64_t *glinkintr_base_addr,
				   uint64_t *glinkintr_size,
				   uint64_t *glinkintrindex_base_addr,
				   uint64_t *glinkintrindex_size);

extern void minidump_get_glinksend(uint64_t *glinksend_base_addr,
				   uint64_t *glinksend_size,
				   uint64_t *glinksendindex_base_addr,
				   uint64_t *glinksendindex_size);

extern void minidump_get_glink_work(uint64_t *glink_work_base_addr,
				    uint64_t *glink_work_size,
				    uint64_t *glinkworkindex_base_addr,
				    uint64_t *glinkworkindex_size);

extern void minidump_get_glinkwork_schedule(uint64_t *glinkwork_schedule_base_addr,
					    uint64_t *glinkwork_schedule_size,
					    uint64_t *glinkwork_sche_index_base_addr,
					    uint64_t *glinkwork_sche_index_size);

extern void minidump_get_glinkwork_cancel(uint64_t *glinkwork_cancel_base_addr,
					  uint64_t *glinkwork_cancel_size,
					  uint64_t *glinkwork_cancel_index_base_addr,
					  uint64_t *glinkwork_cancel_index_size);
#endif /* CONFIG_RPMSG_QCOM_GLINK */

#if IS_ENABLED(CONFIG_QCOM_SMP2P)
extern void minidump_get_smp2pintr(uint64_t *smp2pintr_base_addr,
				   uint64_t *smp2pintr_size,
				   uint64_t *smp2pintrindex_addr,
				   uint64_t *smp2pintrindex_size);
#endif /* CONFIG_QCOM_SMP2P */

extern struct list_head *minidump_modules;
char *minidump_module_list[MINIDUMP_MODULE_COUNT] = {0};
extern int log_buf_len;

#define MINIDUMP2MEM_CMN_HEADER_SIZE		(32)
#define MINIDUMP_MAGIC1_COOKIE			(0x4D494E49)	/* MINI */
#define MINIDUMP_MAGIC2_COOKIE			(0x44554D50)	/* DUMP */

static int minidump2mem_open(struct inode *inode, struct file *file)
{
	if (!mutex_trylock(&dump2mem_info.dev_lock))
		return -EBUSY;

	return 0;
}

static ssize_t minidump2mem_read(struct file *file, char __user *buf,
				 size_t count, loff_t *ppos)
{
	size_t copy_size = count;
	int ret;

	if (*ppos >= dump2mem_info.max_dump_sz)
		return 0;

	else if ((*ppos + count) > dump2mem_info.max_dump_sz)
		copy_size = (dump2mem_info.max_dump_sz - *ppos);

	ret = copy_to_user(buf, (dump2mem_info.rsvd_mem_ptr + *ppos),
			  copy_size);
	if (ret)
		pr_err("copy_to_user err, copied only: %d \n", ret);

	*ppos += (count - ret);
	return (count - ret);
}

static int minidump2mem_release(struct inode *inode, struct file *file)
{
	int dump_minor_dev = iminor(inode);
	int dump_major_dev = imajor(inode);

	device_destroy(dump2mem_info.dev_class,
			MKDEV(dump_major_dev, dump_minor_dev));
	class_destroy(dump2mem_info.dev_class);
	unregister_chrdev(dump_major_dev, "minidump2mem");

	/* clear dump2mem identifier in memory */
	memset(dump2mem_info.rsvd_mem_ptr, 0,
			MINIDUMP2MEM_CMN_HEADER_SIZE);
	memunmap(dump2mem_info.rsvd_mem_ptr);
	dump2mem_info.rsvd_mem_ptr = NULL;
	dump2mem_info.max_dump_sz = 0;
	dump2mem_info.dev_major_no = 0;
	dump2mem_info.dev_class = NULL;

	mutex_unlock(&dump2mem_info.dev_lock);
	return 0;
}

/* file ops for /dev/minidump2mem */
static const struct file_operations minidump2mem_ops = {
	.open       =   minidump2mem_open,
	.read       =   minidump2mem_read,
	.release    =   minidump2mem_release,
};

static void dump2mem_workfn(struct work_struct *work)
{
	struct device *dump2mem_dev;

	dump2mem_info.rsvd_mem_ptr = memremap(dump2mem_info.rsvd_mem->base,
			dump2mem_info.rsvd_mem->size, MEMREMAP_WB);
	if (!dump2mem_info.rsvd_mem_ptr) {
		pr_err("Unable to memremap rsvd region err\n");
		return;
	}

	if ((*((uint32_t *)&dump2mem_info.rsvd_mem_ptr[0])
			!= MINIDUMP_MAGIC1_COOKIE) ||
			(*((uint32_t *)&dump2mem_info.rsvd_mem_ptr[4])
			!= MINIDUMP_MAGIC2_COOKIE)) {
		pr_info("Minidump: dump2mem magic not present!\n");
		memunmap(dump2mem_info.rsvd_mem_ptr);
		dump2mem_info.rsvd_mem_ptr = NULL;
		return;
	}

	dump2mem_info.max_dump_sz =
		*((uint32_t *)&dump2mem_info.rsvd_mem_ptr[12]);
	dump2mem_info.max_dump_sz = ALIGN(dump2mem_info.max_dump_sz, 64);

	mutex_init(&dump2mem_info.dev_lock);

	dump2mem_info.dev_major_no = register_chrdev(UNNAMED_MAJOR,
			"minidump2mem", &minidump2mem_ops);
	if (dump2mem_info.dev_major_no < 0) {
		pr_err("Unable to allocate a major number err = %d \n",
				dump2mem_info.dev_major_no);
		return;
	}

	dump2mem_info.dev_class = class_create("minidump2mem");
	if (IS_ERR(dump2mem_info.dev_class)) {
		pr_err("Unable to create dump class = %ld\n",
				PTR_ERR(dump2mem_info.dev_class));
		return;
	}

	dump2mem_dev = device_create(dump2mem_info.dev_class, NULL,
			MKDEV(dump2mem_info.dev_major_no, 0), NULL,
			"minidump2mem");
	if (IS_ERR(dump2mem_dev)) {
		pr_err("Unable to create a device err = %ld\n",
				PTR_ERR(dump2mem_dev));
		return;
	}

	return;
}

/*
* Function: mini_dump_open
*
* Description: Traverse metadata list and store valid address
* size pairs in dump segment list for minidump device node. Also
* save useful metadata information of segment size, physical address
* and dump type per dump segment.
*
* Return: 0
*/
static int mini_dump_open(struct inode *inode, struct file *file) {
	struct minidump_metadata_list *cur_node;
	struct list_head *pos;
	unsigned long flags;
	struct dump_segment *segment = NULL, *tmp;
	int index = 0;

	/* Signal that device has been opened */
	complete(&minidump_open_complete);

	if (!tlv_msg.msg_buffer)
		return -ENOMEM;

	minidump.hdr.seg_size = (unsigned int *)
		kmalloc((sizeof(int) * minidump.hdr.num_seg), GFP_KERNEL);
	minidump.hdr.phy_addr =(unsigned long *)
		kmalloc((sizeof(unsigned long) *  minidump.hdr.num_seg), GFP_KERNEL);
	minidump.hdr.type = (unsigned char *)
		kmalloc((sizeof(unsigned char) * minidump.hdr.num_seg), GFP_KERNEL);

	if (!minidump.hdr.seg_size || !minidump.hdr.phy_addr ||
			!minidump.hdr.type)
		goto err_free_hdr;

	INIT_LIST_HEAD(&minidump.dump_segments);
	spin_lock_irqsave(&tlv_msg.spinlock, flags);

	/* Traverse Metadata list and store valid address-size pairs in
	* dump segment list for /dev/minidump
	*/
	list_for_each(pos, &metadata_list.list) {
		cur_node = list_entry(pos, struct minidump_metadata_list, list);

		if (cur_node->va != INVALID) {
			segment = (struct dump_segment *)
				kmalloc(sizeof(struct dump_segment), GFP_ATOMIC);

			if (!segment) {
				spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
				pr_err("\nMinidump: Unable to allocate memory for dump segment");
				goto err_free_segs;
			}

			switch (cur_node->type) {
			case QCA_WDT_LOG_DUMP_TYPE_DMESG:
				segment->size = log_buf_len;
				break;

			case QCA_WDT_LOG_DUMP_TYPE_MMU_INFO:
			case QCA_WDT_LOG_DUMP_TYPE_MOD_INFO:
				segment->size = *(unsigned long *)(uintptr_t)
						 ((unsigned long)__va(cur_node->size));
				break;

			default:
				if (minidump_type != MINIDUMP_CRASH_TYPE_LIVEDUMP) {
					if (!(cur_node->crashtype &
					    MINIDUMP_CRASH_TYPE_FW || cur_node->crashtype &
					    MINIDUMP_CRASH_TYPE_DEFAULT)) {
						continue;
					}
				}
				segment->size = cur_node->size;
			}

			segment->addr = cur_node->va;
			segment->meta_node = cur_node;
			segment->meta_size = cur_node->size;
			segment->name = cur_node->name ?
					kstrdup(cur_node->name, GFP_ATOMIC) : NULL;
			segment->needs_staging_buf = cur_node->name &&
					!strcmp(cur_node->name, "procd");
			list_add_tail(&(segment->node), &(minidump.dump_segments));
			minidump.hdr.total_size += segment->size;
			minidump.hdr.seg_size[index] = segment->size;
			minidump.hdr.phy_addr[index] = cur_node->pa;
			minidump.hdr.type[index] = cur_node->type;
			minidump.hdr.dump_seg_num++;
			index++;
		}
	}
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);

	file->f_mode |= minidump.fmode;
	file->private_data = (void *)&minidump;

	return 0;

err_free_segs:
	list_for_each_entry_safe(segment, tmp, &minidump.dump_segments, node) {
		list_del(&segment->node);
		kfree(segment->name);
		kfree(segment);
	}
	minidump.hdr.total_size = 0;
	minidump.hdr.dump_seg_num = 0;
err_free_hdr:
	kfree(minidump.hdr.seg_size);
	kfree(minidump.hdr.phy_addr);
	kfree(minidump.hdr.type);
	minidump.hdr.seg_size = NULL;
	minidump.hdr.phy_addr = NULL;
	minidump.hdr.type = NULL;
	return -ENOMEM;
}

/*
* Function: mini_dump_release
*
* Description: Free resources for minidump device node
*
* Return: 0
*/
static int mini_dump_release(struct inode *inode, struct file *file)
{
	struct dump_segment *segment, *tmp;

	struct dumpdev *dfp = (struct dumpdev *) file->private_data;

	if (dump_major != imajor(inode)) {
		pr_err("Minidump: Invalid device id dump_major = %d "
		       "dump_major_dev = %d\n", dump_major, imajor(inode));
		return 0;
	}
	list_for_each_entry_safe(segment, tmp, &dfp->dump_segments, node) {
		list_del(&segment->node);
		kfree(segment->name);
		kfree(segment);
	}

	complete(&minidump_complete);

	return 0;
}

/*
* Function: mini_dump_read
*
* Description: Traverse dump segment list and copy dump segment
* content into user space buffer
*
* Return: 0
*/
static ssize_t mini_dump_read(struct file *file, char __user *buf,
    size_t count, loff_t *ppos)
{
	int ret = 0;
	int seg_num = 0;
	struct dumpdev *dfp = (struct dumpdev *) file->private_data;
	struct dump_segment *segment, *tmp;
	int copied = 0;
	unsigned long va, meta_size;

	list_for_each_entry_safe(segment, tmp, &dfp->dump_segments, node) {
		size_t pending = 0;
		seg_num++;

		va = READ_ONCE(segment->meta_node->va);
		smp_rmb();
		meta_size = READ_ONCE(segment->meta_node->size);
		if (va != segment->addr || meta_size != segment->meta_size) {
			pr_info("Minidump: segment addr %lx invalidated (removed) before read, skipping\n",
				segment->addr);
			list_del(&segment->node);
			kfree(segment->name);
			kfree(segment);
			continue;
		}

		pending = segment->size;

		pr_debug("Minidump: Segment name : %s and addr %lx\n",
				segment->name, segment->addr);

		if (segment->needs_staging_buf) {
			/*
			 * task_struct (and other hardened-usercopy restricted
			 * slab objects) cannot be copy_to_user()'d directly -
			 * mm/usercopy.c rejects it since only the embedded
			 * thread_struct sub-range is on that cache's usercopy
			 * whitelist. Stage a live copy through a plain kmalloc
			 * buffer, which carries a full-object usercopy
			 * whitelist, immediately before the copy.
			 */
			void *staging_buf = kmalloc(pending, GFP_KERNEL);

			if (!staging_buf) {
				pr_err("\n Minidump: Unable to allocate staging buffer for %s",
				       segment->name);
				list_del(&segment->node);
				kfree(segment->name);
				kfree(segment);
				continue;
			}

			memcpy(staging_buf, (const void *)(uintptr_t)segment->addr, pending);
			ret = copy_to_user(buf, staging_buf, pending);
			kfree(staging_buf);
		} else {
			ret = copy_to_user(buf, (const void *)(uintptr_t)segment->addr, pending);
		}

		if (ret) {
			pr_err("\n Minidump: copy_to_user error");
			return 0;
		}

		buf = buf + (pending - ret);
		copied = copied + (pending - ret);

		list_del(&segment->node);
		kfree(segment->name);
		kfree(segment);
	}

	return copied;
}

/*
* Function: mini_dump_ioctl
*
* Description: Based on ioctl code, copy relevant metadata
* information to userspace buffer.
*
* Return: 0
*/
static long mini_dump_ioctl(struct file *file, unsigned int ioctl_num,
	unsigned long arg) {

	int ret = 0;
	struct dumpdev *dfp = (struct dumpdev *) file->private_data;

	switch (ioctl_num) {
		case MINIDUMP_IOCTL_PREPARE_HDR:
			ret = copy_to_user((void __user *)arg,
			(const void *)(uintptr_t)(&(dfp->hdr)), sizeof(dfp->hdr));
			break;
		case MINIDUMP_IOCTL_PREPARE_SEG:
			ret = copy_to_user((void __user *)arg,
			(const void *)(uintptr_t)((dfp->hdr.seg_size)),
			(sizeof(int) * minidump.hdr.dump_seg_num));
			break;
		case MINIDUMP_IOCTL_PREPARE_TYP:
			ret = copy_to_user((void __user *)arg,
			(const void *)(uintptr_t)((dfp->hdr.type)),
			(sizeof(unsigned char) * minidump.hdr.dump_seg_num));
			break;
		case MINIDUMP_IOCTL_PREPARE_PHY:
			ret = copy_to_user((void __user *)arg,
			(const void *)(uintptr_t)((dfp->hdr.phy_addr)),
			(sizeof(unsigned long) * minidump.hdr.dump_seg_num));
			break;
		default:
			ret = -EINVAL;
			break;
	}
	return ret;
}

/* file ops for /dev/minidump */
static const struct file_operations mini_dump_ops = {
	.open       =   mini_dump_open,
	.read       =   mini_dump_read,
	.unlocked_ioctl = mini_dump_ioctl,
	.release    =   mini_dump_release,
};

/*
 * Note : This API will be revoked once dependency Host changes get merged
 */
int do_minidump(void)
{
	return do_dump_minidump(MINIDUMP_CRASH_TYPE_HOST |
				MINIDUMP_CRASH_TYPE_FW);
}
EXPORT_SYMBOL(do_minidump);

/*
 * Function: do_dump_minidump
 *
 * Description: Create and register minidump device node /dev/minidump
 *
 * @param: crashtype associated to dump relevant crash segments
 *
 * Return: 0 in success and err (negative) on failure
 */
int do_dump_minidump(enum minidump_crash_type crashtype)
{

	int ret = 0, count = 0;
	struct device *dump_dev = NULL;
	struct minidump_metadata_list *cur_node;
	struct list_head *pos;
	unsigned long flags;
	minidump_type = crashtype;

	mutex_lock(&g_minidump_lock);
	minidump.hdr.total_size = 0;
	minidump.hdr.dump_seg_num = 0;
	if (!tlv_msg.msg_buffer) {
		pr_err("\n Minidump: Crashdump buffer is empty");
		mutex_unlock(&g_minidump_lock);
		return -ENODATA;
	}

	/* Add subset of kernel module list to minidump metadata list */
	ret = minidump_dump_modules();
	if (ret)
		pr_err("Minidump: Error dumping modules: %d", ret);

	pr_debug("\n Minidump: Size of Metadata file = %ld", minidump_meta_info.mod_log_len);
	pr_debug("\n Minidump: Printing out contents of Metadata list");

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	list_for_each(pos, &metadata_list.list) {
		count++;
		cur_node = list_entry(pos, struct minidump_metadata_list, list);
		if (cur_node->va != 0) {
			if (cur_node->name)
				pr_debug("%s [%lx] size=%lx ---> ", cur_node->name,
					 cur_node->va, cur_node->size);
			else
				pr_debug(" un-named [%lx] size=%lx ---> ",
					 cur_node->va, cur_node->size);
		}
	}
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	pr_debug("\n Minidump: # nodes in the Metadata list = %d", count);
	pr_debug("\n Minidump: Size of node in Metadata list = %ld\n",
		 (unsigned long)sizeof(struct minidump_metadata_list));

	init_completion(&minidump_open_complete);
	init_completion(&minidump_complete);
	if (dump_class || dump_major) {
		pr_err("Already minidump virtual class or device exists\n");
		mutex_unlock(&g_minidump_lock);
		return -EBUSY;
	}

	dump_major = register_chrdev(UNNAMED_MAJOR, "minidump", &mini_dump_ops);
	if (dump_major < 0) {
		ret = dump_major;
		pr_err("Unable to allocate a major number err = %d\n", ret);
		goto reg_failed;
	}

	dump_class = class_create("minidump");
	if (IS_ERR(dump_class)) {
		ret = PTR_ERR(dump_class);
		pr_err("Unable to create dump class = %d\n", ret);
		goto class_failed;
	}

	dump_dev = device_create(dump_class, NULL, MKDEV(dump_major, 0), NULL,
				 minidump.name);
	if (IS_ERR(dump_dev)) {
		ret = PTR_ERR(dump_dev);
		pr_err("Unable to create a device err = %d\n", ret);
		goto device_failed;
	}

	/* Two-phase timeout approach:
	 * Phase 1: Wait for userspace to open the device (20 seconds)
	 * Phase 2: Wait for userspace to close the device (60 seconds)
	 */

	/* Phase 1: Wait for device open */
	ret = wait_for_completion_timeout(&minidump_open_complete,
					  msecs_to_jiffies(MINIDUMP_OPEN_TIMEOUT_MSECS));
	if (ret == 0) {
		/* Timeout occurred - userspace didn't open the device.
		 * The device was successfully created above, so we must
		 * destroy it before destroying the class
		 */
		pr_err("Minidump: Timeout waiting for userspace to open device\n");
		ret = -ETIMEDOUT;
		goto destroy_device;
	}

	/* Phase 2: Wait for device close/release */
	ret = wait_for_completion_timeout(&minidump_complete,
					  msecs_to_jiffies(MINIDUMP_COMPLETE_TIMEOUT_MSECS));
	if (ret == 0) {
		/* Timeout occurred - userspace didn't close the device */
		pr_err("Minidump: Timeout waiting for userspace to close device\n");
		ret = -ETIMEDOUT;
	} else {
		/* Completion signaled successfully */
		ret = 0;
	}

	/* Cleanup allocated resources */
	kfree(minidump.hdr.seg_size);
	kfree(minidump.hdr.phy_addr);
	kfree(minidump.hdr.type);
	minidump.hdr.seg_size = NULL;
	minidump.hdr.phy_addr = NULL;
	minidump.hdr.type = NULL;

destroy_device:
	device_destroy(dump_class, MKDEV(dump_major, 0));

device_failed:
	class_destroy(dump_class);
class_failed:
	unregister_chrdev(dump_major, "minidump");
reg_failed:
	dump_major = 0;
	dump_class = NULL;
	mutex_unlock(&g_minidump_lock);
	return ret;

}
EXPORT_SYMBOL(do_dump_minidump);

/*
 * NOTE: This write() call blocks for up to
 * MINIDUMP_OPEN_TIMEOUT_MSECS + MINIDUMP_COMPLETE_TIMEOUT_MSECS
 * (currently up to 80 seconds) while userspace collects /dev/minidump.
 * Callers must not treat this as a fast/non-blocking operation.
 */
static ssize_t ctx_save_debugfs_write(struct file *file, const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	char buf[4];
	int ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	if (*ppos != 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (!sysfs_streq(buf, "1"))
		return -EINVAL;

	ret = do_dump_minidump(MINIDUMP_CRASH_TYPE_LIVEDUMP);
	if (ret) {
		pr_info("Minidump: unable to init minidump dev node: %d\n", ret);
		return ret;
	}

	return count;
}

static const struct file_operations ctx_save_debugfs_fops = {
	.owner	= THIS_MODULE,
	.open	= simple_open,
	.write	= ctx_save_debugfs_write,
	.llseek	= noop_llseek,
};
#endif /* CONFIG_QCA_MINIDUMP */

/*
* Function: ctx_save_replace_tlv
* Description: Adds dump segment as a TLV into the global crashdump
* buffer at specified offset.
*
* @param:	[in] type - Type associated with Dump segment
*		[in] size - Size associted with Dump segment
*		[in] data - Physical address of the Dump segment
*		[in] offset - offset at which TLV entry is added to the crashdump
*		buffer
*
* Return: 0 on success, -ENOBUFS on failure
*/
int ctx_save_replace_tlv(unsigned char type, unsigned int size, const char *data, unsigned char *offset)
{
	unsigned char *x;
	unsigned char *y;
	unsigned long flags;

	if (!tlv_msg.msg_buffer) {
		return -ENOMEM;
	}

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	x = offset;
	y = tlv_msg.msg_buffer + tlv_msg.len;

	if ((x + CTX_SAVE_SCM_TLV_TYPE_LEN_SIZE + size) >= y) {
		spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
		return -ENOBUFS;
	}

	x[0] = type;
	x[1] = size;
	x[2] = size >> 8;

	memcpy(x + 3, data, size);
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);

	return 0;
}
/*
* Function: ctx_save_add_tlv
* Description: Appends dump segment as a TLV entry to the end of the
* global crashdump buffer.
*
* @param: 	[in] type - Type associated with Dump segment
*		[in] size - Size associated with Dump segment
*		[in] data - Physical address of the Dump segment
*
* Return: 0 on success, -ENOBUFS on failure
*/
int ctx_save_add_tlv(unsigned char type, unsigned int size, const char *data)
{
	unsigned char *x;
	unsigned char *y;
	unsigned long flags;

	if (!tlv_msg.msg_buffer) {
		return -ENOMEM;
	}

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	x = tlv_msg.cur_msg_buffer_pos;
	y = tlv_msg.msg_buffer + tlv_msg.len;

	if ((x + CTX_SAVE_SCM_TLV_TYPE_LEN_SIZE + size) >= y) {
		spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
		return -ENOBUFS;
	}

	x[0] = type;
	x[1] = size;
	x[2] = size >> 8;

	memcpy(x + 3, data, size);

	tlv_msg.cur_msg_buffer_pos +=
		(size + CTX_SAVE_SCM_TLV_TYPE_LEN_SIZE);

	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	return 0;
}

/*
* Function: minidump_remove_segments
* Description: Traverse metadata list and search for the TLV
* entry corresponding to the input virtual address. If found,
* set va of the Metadata list node to 0 and invalidate the TLV
* entry in the crashdump buffer by setting type to
* QCA_WDT_LOG_DUMP_TYPE_EMPTY
*
* @param: [in] virt_addr - virtual address of the TLV to be invalidated
*
* Return: 0
*/
#ifdef CONFIG_QCA_MINIDUMP
int minidump_remove_segments(const uint64_t virt_addr)
{
	struct minidump_metadata_list *cur_node;
	struct list_head *pos;
	unsigned long flags;

	if (!tlv_msg.msg_buffer) {
		return -ENOMEM;
	}
	if (!virt_addr) {
		pr_info("\nMINIDUMP: Attempt to remove an invalid VA.");
		return 0;
	}

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	/* Traverse Metadata list*/
	list_for_each(pos, &metadata_list.list) {
		cur_node = list_entry(pos, struct minidump_metadata_list, list);
		if (cur_node->va == virt_addr) {
			/* If entry with a matching va is found, invalidate
			 * this entry by setting va to 0
			 */
			WRITE_ONCE(cur_node->size, INVALID);
			/* Pairs with smp_rmb() in mini_dump_read() */
			smp_wmb();
			WRITE_ONCE(cur_node->va, INVALID);
			/* Invalidate TLV entry in the crashdump buffer by setting type
			 * ( value pointed to by cur_node->tlv_offset ) to
			 * QCA_WDT_LOG_DUMP_TYPE_EMPTY
			 */
			*(cur_node->tlv_offset) = QCA_WDT_LOG_DUMP_TYPE_EMPTY;

			kfree(cur_node->name);
			cur_node->name = NULL;

			/* If the metadata list node has an entry in the Metadata file,
			 * invalidate that entry.
			 */
			if (cur_node->modinfo_offset)
				memset((void *)(uintptr_t)cur_node->modinfo_offset, '\0',
				       METADATA_FILE_ENTRY_LEN);

			/* If the metadata list node has an entry in the MMU Metadata file,
			 * invalidate that entry.
			 */
			if (cur_node->mmuinfo_offset)
				memset((void *)(uintptr_t)cur_node->mmuinfo_offset, '\0',
				       MMU_FILE_ENTRY_LEN);

			minidump.hdr.num_seg--;

			/* Decrement crash type statistics when removing a TLV */
			minidump_update_crashtype_stats(cur_node->crashtype, false);

			break;
		}
	}
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	return 0;
}
EXPORT_SYMBOL(minidump_remove_segments);

/*
* Function: minidump_traverse_metadata_list
*
* Description: Maintain a Metadata list to keep track
* of TLVs in the crashdump buffer and entries in the Meta
* data file and MMU Metadata file.
*
* Each node in the Metadata list stores the name and virtual
* address associated with the dump segments and three offsets,
* tlv_offset, mod_offset and mmu_offset that stores the offset
* corresponding to the TLV in the crashdump buffer and the
* entries in the Metadata file and MMU Metadata file.
*
*                    Metadata file (12 K)   MMU Metadata file(12 K)
*                   |-------------|             |------------|
*                   |  Entry 1    |<--|         |  Entry 1   |
*                   |-------------|   |         |------------|
*                   |  Entry 2    |   | |---->  |  Entry 2   |
*                   |-------------|   | |       |------------|
*              |--->|  Entry 3    |   | |       |  Entry 3   |
*              |    |-------------|   | |       |------------|
*              |    |  Entry 4    |   | |   |-->|  Entry 4   |
*              |    |-------------|   | |   |   |------------|
*              |    |  Entry n    |   | |   |   |  Entry n   |
*              |    |-------------|   | |   |   |------------|
*              |                      | |   |
*              | |--------------------|-|---|
*              | |     Metadata List  | |
*      --------------------------------------------------------
*     | Node | Node | Node | Node | Node | Node | Node | Node |
*     |  1   |  2   |  3   |  4   |  5   |  6   |  7   |  n   |
*     --------------------------------------------------------
*              |                        |
*              |                        |
*              |-------------------|    |
*                         --------------|
*                         |        |
*                        \/       \/
*   --------------------------------------------------------------
*   |        |         |       |       |        |       |        |
*   | TLV    | TLV     | TLV   | TLV   | TLV    | TLV   | TLV    |
*   |        |         |       |       |        |       |        |
*   --------------------------------------------------------------
*                      Crashdump Buffer (12 K)
*
* When a dump segment needs to be added, the Metadata list is travered
* to check if any invalid entries (entries with va = 0) exist. If an invalid
* enrty exists, name and va of the node is updated with info from new dump segment
* and the dump segment is added as a TLV in the crashdump buffer at tlv_offset. If
* the dumpsegment has a valid name, entry is added to the Metadata file at mod_offset.
*
*
* @param: name - name associated with TLV
*	[in]  virt_addr - virtual address of the Dump segment to be added
*	[in]  phy_addr - physical address of the Dump segment to be added
*	[out] tlv_offset - offset at which corresponding TLV entry will be
*	      added to the crashdump buffer
*
* Return: 'REPLACE' if TLV needs to be inserted into the crashdump buffer at
*	offset position. 'APPEND' if TLV needs to be appended to the crashdump buffer.
*	Also tlv_offset is updated to offset at which corresponding TLV entry will be
*	added to the crashdump buffer. Return -ENOMEM if new list node was not created
*   due to an alloc failure or NULL address. Return -EINVAL if there is an attempt to
*   add a duplicate entry
*/
int minidump_traverse_metadata_list(const char *name, const unsigned long
		virt_addr, const unsigned long phy_addr, unsigned
		char **tlv_offset, unsigned long size, unsigned char type,
		enum minidump_crash_type crashtype)
{

	unsigned long flags;
	struct minidump_metadata_list *cur_node;
	struct minidump_metadata_list *list_node;
	struct list_head *pos;
	int invalid_flag = 0;
	cur_node = NULL;

	/* If tlv_msg has not been initialized with non NULL value , return error*/
	if (!tlv_msg.msg_buffer) {
		return -ENOMEM;
	}

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	list_for_each(pos, &metadata_list.list) {
		/* Traverse Metadata list to check if dump sgment to be added
		already has a duplicate entry in the crashdump buffer. Also store address
		of first invalid entry , if it exists. Return EINVAL*/
		list_node = list_entry(pos, struct minidump_metadata_list, list);
		if (list_node->va == virt_addr && list_node->size == size) {
			spin_unlock_irqrestore(&tlv_msg.spinlock,
					flags);
		pr_debug("Minidump: TLV entry with this VA is already present %s %lx\n",
			 name, virt_addr);
			return -EINVAL;
		}

		if (!invalid_flag) {
			if (list_node->va == INVALID) {
				cur_node = list_node;
				invalid_flag = 1;
			}
		}
	}

	if (invalid_flag && cur_node) {
		/* If an invalid entry exits, update node entries and use
		* offset values to write TLVs to the crashdump buffer and
		* an entry in the Metadata file if applicable.
		*/
		*tlv_offset = cur_node->tlv_offset;
		WRITE_ONCE(cur_node->va, virt_addr);
		cur_node->pa = phy_addr;
		WRITE_ONCE(cur_node->size, size);
		cur_node->type = type;
		cur_node->crashtype = crashtype;
		minidump.hdr.num_seg++;

		/* Update crash type statistics when re-using an
		 * invalidated slot (REPLACE case).
		 */
		minidump_update_crashtype_stats(crashtype, true);

		if (cur_node->modinfo_offset != 0) {
		/* If the metadata list node has an entry in the Metadata file,
		* invalidate that entry and update metadata file pointer with the
		* value at mod_offset.
		*/
			minidump_meta_info.cur_modinfo_offset = cur_node->modinfo_offset;
			if (name)
				cur_node->name = kstrndup(name, strlen(name), GFP_ATOMIC);
		} else {
			if (name) {
				/* If the metadta list node does not have an entry in the
				* Metdata file, update metadata file pointer to point
				* to the end of the metadata file.
				*/
				cur_node->modinfo_offset = minidump_meta_info.cur_modinfo_offset;
				cur_node->name = kstrndup(name, strlen(name), GFP_ATOMIC);
			}
		}

		/* If the metadata list node has an entry in the MMU Metadata file,
		* invalidate that entry and update the MMU metadata file pointer with the
		* value at mmu_offset else update the current mode mmu_offset
		* as current MMU metadata file pointer.
		*/
		if (cur_node->mmuinfo_offset != 0)
			minidump_meta_info.cur_mmuinfo_offset = cur_node->mmuinfo_offset;
		else
			cur_node->mmuinfo_offset = minidump_meta_info.cur_mmuinfo_offset;

		spin_unlock_irqrestore(&tlv_msg.spinlock,
				flags);
		/* return REPLACE to indicate TLV needs to be inserted to the crashdump buffer*/
		return REPLACE;
	}

	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	/*
	* If no invalid entry was found, create new node provided the
	* crashdump buffer, metadata file and mmu metadata file are not full.
	*/
	if ((tlv_msg.cur_msg_buffer_pos + CTX_SAVE_SCM_TLV_TYPE_LEN_SIZE +
			sizeof(struct minidump_tlv_info) >=
			tlv_msg.msg_buffer + tlv_msg.len) ||
			(minidump_meta_info.mod_log_len + METADATA_FILE_ENTRY_LEN >= METADATA_FILE_SZ)) {
		pr_err("Minidump: Buffer/Metadata file full for segment '%s' (addr=0x%lx, size=0x%lx, "
		       "type=%d, crashtype=0x%x). Total TLV count: %d. "
		       "TLV buffer: used=%ld, total=%u. MOD metadata: used=%ld, total=%d. "
		       "Crashtype 0x%x consuming TLVs.\n",
		       name ? name : "unnamed", virt_addr, size, type, crashtype,
		       minidump.hdr.num_seg,
		       (long)(tlv_msg.cur_msg_buffer_pos - tlv_msg.msg_buffer), tlv_msg.len,
		       minidump_meta_info.mod_log_len, METADATA_FILE_SZ, crashtype);
		return -ENOMEM;
	}

	if ((tlv_msg.cur_msg_buffer_pos + CTX_SAVE_SCM_TLV_TYPE_LEN_SIZE +
			sizeof(struct minidump_tlv_info) >=
			tlv_msg.msg_buffer + tlv_msg.len) ||
			(minidump_meta_info.mmu_log_len + MMU_FILE_ENTRY_LEN >= MMU_FILE_SZ)) {
		pr_err("Minidump: Buffer/MMU metadata file full for segment '%s' (addr=0x%lx, size=0x%lx, "
		       "type=%d, crashtype=0x%x). Total TLV count: %d. "
		       "TLV buffer: used=%ld, total=%u. MMU metadata: used=%ld, total=%d. "
		       "Crashtype 0x%x consuming TLVs.\n",
		       name ? name : "unnamed", virt_addr, size, type, crashtype,
		       minidump.hdr.num_seg,
		       (long)(tlv_msg.cur_msg_buffer_pos - tlv_msg.msg_buffer), tlv_msg.len,
		       minidump_meta_info.mmu_log_len, MMU_FILE_SZ, crashtype);
		return -ENOMEM;
	}

	cur_node = (struct minidump_metadata_list *)
				 kmalloc(sizeof(struct minidump_metadata_list), GFP_ATOMIC);

	if (!cur_node) {
		pr_err("Minidump: kmalloc failed for metadata list node for segment '%s' "
		       "(addr=0x%lx, size=0x%lx, type=%d, crashtype=0x%x). "
		       "Total TLV count: %d. Crashtype 0x%x consuming TLVs.\n",
		       name ? name : "unnamed", virt_addr, size, type, crashtype,
		       minidump.hdr.num_seg, crashtype);
		return -ENOMEM;
	}

	if (name != NULL) {
		/* If dump segment has a valid name, update name and offset with
		* pointer to the Metadata file
		*/
		cur_node->modinfo_offset = minidump_meta_info.cur_modinfo_offset;
		cur_node->name = kstrndup(name, strlen(name), GFP_ATOMIC);
	} else {
		/* If dump segment does not have a valid name, set name to null and
		* mod_offset to 0
		*/
		cur_node->modinfo_offset = 0;
		cur_node->name = NULL;
	}
	/* Update va and offsets to crashdump buffer and MMU Metadata file*/
	cur_node->va = virt_addr;
	cur_node->size = size;
	cur_node->pa = phy_addr;
	cur_node->type = type;
	cur_node->crashtype = crashtype;
	cur_node->tlv_offset = tlv_msg.cur_msg_buffer_pos;
	cur_node->mmuinfo_offset = minidump_meta_info.cur_mmuinfo_offset;
	minidump.hdr.num_seg++;

	/* Update crash type statistics when adding a new TLV (APPEND case) */
	minidump_update_crashtype_stats(crashtype, true);

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	list_add_tail(&(cur_node->list), &(metadata_list.list));
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	/* return APPEND to indicate TLV needs to be appended to the crashdump buffer*/
	return APPEND;
}

/* Function: minidump_traverse_module_list
 *
 * Description: traverse through the existing array, if modules exists ignore
 *		if not exists add module name in to an array
 *
 * @param: [in] mod_name - module name for respective structure passed.
 * Return: 0 on success, -EINVAL on invalid module name, -ENOMEM on buffer issue
 */
int minidump_traverse_module_list(const char *mod_name)
{
	int index = 0;

	if (!mod_name) {
		pr_err("Minidump: Invalid module name passed\n");
		return -EINVAL;
	}
	if (minidump_modules_count >= MINIDUMP_MODULE_COUNT) {
		pr_err("Minidump: Module buffer is full, failed to add module %s\n", mod_name);
		return -ENOMEM;
	}

	while (minidump_module_list[index] && index < MINIDUMP_MODULE_COUNT) {
		if (!strcmp(minidump_module_list[index], mod_name)) {
			pr_debug("Minidump: %s module already exists in modules list\n", mod_name);
			return 0;
		}
		index++;
	}
	char *addr = kstrndup(mod_name, strlen(mod_name), GFP_ATOMIC);

	if (addr) {
		minidump_module_list[index] = addr;
		minidump_modules_count++;
	} else {
		pr_err("Minidump: Failed to allocate memory for modulename %s\n", mod_name);
		return -ENOMEM;
	}
	return 0;
}
/*
* Function: minidump_fill_tlv_crashdump_buffer
*
* Description: Add TLV entries into the global crashdump
* buffer at specified offset.
*
* @param: [in] start_address - Physical address of Dump segment
*		[in] type - Type associated with the	Dump segment
*		[in] size - Size associated with the Dump segment
*		[in] replace - Flag used to determine if TLV entry needs to be
*		inserted at a specified offset or appended to the end of
*		the crashdump buffer
*		[in] tlv_offset - offset at which TLV entry is added to the
*		crashdump buffer
*
* Return: 0 on success, -ENOBUFS on failure
*/
int minidump_fill_tlv_crashdump_buffer(const uint64_t start_addr, uint64_t size,
		enum minidump_tlv_type type, unsigned int replace, unsigned char *tlv_offset,
		enum minidump_crash_type crashtype)
{
	struct minidump_tlv_info minidump_tlv_info;

	int ret;

	minidump_tlv_info.start = start_addr;
	minidump_tlv_info.size = size;
	minidump_tlv_info.crashtype = crashtype;

	if (replace && (*(tlv_offset) == QCA_WDT_LOG_DUMP_TYPE_EMPTY)) {
		ret = ctx_save_replace_tlv(type,
				sizeof(minidump_tlv_info),
				(unsigned char *)&minidump_tlv_info, tlv_offset);
	} else {
		ret = ctx_save_add_tlv(type,
			sizeof(minidump_tlv_info),
			(unsigned char *)&minidump_tlv_info);
	}

	if (ret) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret);
		return ret;
	}

	if (tlv_msg.cur_msg_buffer_pos >=
		tlv_msg.msg_buffer + tlv_msg.len){
		pr_err("MINIDUMP buffer overflow %d\n", (int)type);
		return -ENOBUFS;
	}
	*tlv_msg.cur_msg_buffer_pos =
		QCA_WDT_LOG_DUMP_TYPE_INVALID;

	return 0;
}

/*
* Function: minidump_virt_to_phys
*
* Description: Convert virtual address to physical address, handling both
* linear mapping addresses and vmalloc/module addresses correctly.
*
* @param: [in] virt_addr - Virtual address to convert
*
* Return: Physical address on success, 0 on failure
*/
static uint64_t minidump_virt_to_phys(uint64_t virt_addr)
{
	struct page *page;

	if (is_vmalloc_or_module_addr((const void *)(uintptr_t)(virt_addr & (~(PAGE_SIZE - 1))))) {
		page = vmalloc_to_page((const void *)(uintptr_t)(virt_addr & (~(PAGE_SIZE - 1))));
		if (!page) {
			pr_warn("Minidump: Cannot get page for address 0x%llx\n", virt_addr);
			return 0;
		}
		return page_to_phys(page) + offset_in_page(virt_addr);
	} else {
		/* Handle linear mapping addresses */
		return (uint64_t)__pa(virt_addr);
	}
}

/*
* Function: minidump_fill_segments_internal
*
* Description: Add a dump segment as a TLV entry in the Metadata list
* and global crashdump buffer. Store relevant VA and PA information in
* MMU Metadata file. Also writes module information to Metadata text
* file, which is useful for post processing of collected dumps.
*
* @param: [in] start_address - Virtual address of Dump segment
*		[in] type - Type associated with the Dump segment
*		[in] size - Size associated with the Dump segment
*		[in] name - name associated with the Dump segment. Can be set to NULL.
*
* Return: 0 on success, -ENOMEM on failure
*/
int minidump_fill_segments_internal(const u64 start_addr, u64 size,
				    enum minidump_tlv_type type, const char *name,
				    enum minidump_crash_type crashtype)
{

	int ret = 0;
	unsigned int replace = 0;
	uint64_t phys_addr;
	unsigned char *tlv_offset = NULL;

	/* If the crash type enum set passed is not valid then crash type return as invalid */
	if (crashtype >= MINIDUMP_CRASH_TYPE_MAX)
		return -EINVAL;

	phys_addr = minidump_virt_to_phys(start_addr);
	if (!phys_addr) {
		pr_warn("Minidump: Failed to convert virtual address 0x%llx to physical for %s, skipping\n",
			start_addr, name ? name : "unknown");
		return -EINVAL;
	}
	replace = minidump_traverse_metadata_list(name, start_addr, (const unsigned long)phys_addr,
						  &tlv_offset, size, (unsigned char)type,
						  crashtype);
	/* return value of -ENOMEM indicates  new list node was not created
	 * due to an alloc failure. return value of -EINVAL indicates an attempt to
	 * add a duplicate entry
	 */
	if (replace == -EINVAL)
		return 0;

	if (replace == -ENOMEM) {
		pr_err("Minidump: Metadata list full for segment '%s' (crashtype=0x%x)\n",
		       name ? name : "unnamed", crashtype);
		return replace;
	}

	ret = minidump_fill_tlv_crashdump_buffer((const uint64_t)phys_addr, size, type, replace,
						 tlv_offset, crashtype);
	if (ret) {
		pr_err("Minidump: TLV crashdump buffer full for segment '%s' (crashtype=0x%x)\n",
		       name ? name : "unnamed", crashtype);
		return ret;
	}

	minidump_store_mmu_info(start_addr, (const unsigned long)phys_addr);

	if (name)
		minidump_store_module_info(name, start_addr,(const unsigned long)phys_addr, type);

	return 0;
}

/*
* Function: minidump_add_segments
*
* Description: Add a dump segment as a TLV entry in the Metadata list
* and global crashdump buffer. Store relevant VA and PA information in
* MMU Metadata file. Also writes module information to Metadata text
* file, which is useful for post processing of collected dumps.
*
* @param: [in] start_address - Virtual address of Dump segment
*		[in] type - Type associated with the Dump segment
*		[in] size - Size associated with the Dump segment
*		[in] name - name associated with the Dump segment. Can be set to NULL.
*		[in] crashtype - crashtype associated with the tlv to be dumped.
*		[in] module_name - module name associated with the dump segment. Can be set to NULL.
*
* Return: 0 on success, -ENOMEM on failure
*/

int minidump_add_segments(const u64 start_addr, u64 size, enum minidump_tlv_type type,
			  const char *name, enum minidump_crash_type crashtype,
			  const char *module_name)
{
	int ret = 0;

	ret = minidump_fill_segments_internal(start_addr, size, type, name, crashtype);
	if (ret) {
		char crashtype_stats[128];
		minidump_format_crashtype_stats(crashtype_stats, sizeof(crashtype_stats));
		pr_err("Minidump: minidump_fill_segments_internal failed for segment '%s' "
		       "(addr=0x%llx, size=0x%llx, type=%d, crashtype=0x%x) with error %d. "
		       "Total TLV count: %d. Per-crashtype TLV counts: %s\n",
		       name ? name : "unnamed", start_addr, size, type, crashtype, ret,
		       minidump.hdr.num_seg, crashtype_stats);
	} else {
		if (module_name) {
			/* traverse through the metadata module list and add entry if new module */
			/*   passed and ignore if already module exists */
			ret = minidump_traverse_module_list(module_name);
		}
	}
	return ret;
}
EXPORT_SYMBOL(minidump_add_segments);

/*
 * Note : This API will be revoked once dependency Host changes get merged
 */
int minidump_fill_segments(const u64 start_addr, u64 size, enum minidump_tlv_type type,
			   const char *name)
{
	return minidump_fill_segments_internal(start_addr, size, type, name,
					       MINIDUMP_CRASH_TYPE_HOST |
					       MINIDUMP_CRASH_TYPE_FW);
}
EXPORT_SYMBOL(minidump_fill_segments);

/*
* Function: minidump_store_mmu_info
* Description: Add virtual address and physical address
* information to a metadata file 'MMU_INFO.txt' at the
* specified offset. Useful for post processing with the
* collected dumps and offline pagetable constuction
*
* @param: [in] va - Virtual address of Dump segment
*       [in] pa - Physical address of the Dump segment
*
* Return: 0 on success, -ENOBUFS on failure
*/
int minidump_store_mmu_info(const unsigned long va, const unsigned long pa)
{

	char substring[MMU_FILE_ENTRY_LEN];
	int ret_val = 0;
	unsigned long flags;

	if (!tlv_msg.msg_buffer) {
		return -ENOBUFS;
	}

	/* Check for Metadata file overflow */
	if ((minidump_meta_info.cur_mmuinfo_offset == (uintptr_t)minidump_meta_info.mmu_log + minidump_meta_info.mmu_log_len) &&
		(minidump_meta_info.mmu_log_len + MMU_FILE_ENTRY_LEN >= MMU_FILE_SZ)) {
		pr_err("\nMINIDUMP Metadata file overflow error");
		return 0;
	}

	/*
	* Check for valid minidump_meta_info.cur_modinfo_offset value. Ensure
	* that the offset is not NULL and is within bounds
	* of the Metadata file.
	*/

	if ((!(void *)(uintptr_t)minidump_meta_info.cur_mmuinfo_offset) ||
		(minidump_meta_info.cur_mmuinfo_offset < (uintptr_t)minidump_meta_info.mmu_log) ||
		(minidump_meta_info.cur_mmuinfo_offset + MMU_FILE_ENTRY_LEN >=
		((uintptr_t)minidump_meta_info.mmu_log + MMU_FILE_SZ))) {
		pr_err("\nMINIDUMP Metadata file offset error");
		return  -ENOBUFS;
	}

	ret_val = snprintf(substring, MMU_FILE_ENTRY_LEN,
			"\nva=%lx pa=%lx", va,pa);

    /* Check for Metadatafile overflow */
	if (minidump_meta_info.mmu_log_len + MMU_FILE_ENTRY_LEN >=  MMU_FILE_SZ) {
		return -ENOBUFS;
	}

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	memset((void *)(uintptr_t)minidump_meta_info.cur_mmuinfo_offset, '\0', MMU_FILE_ENTRY_LEN);
	snprintf((char *)(uintptr_t)minidump_meta_info.cur_mmuinfo_offset, MMU_FILE_ENTRY_LEN, "%s", substring);

	if (minidump_meta_info.cur_mmuinfo_offset == (uintptr_t)minidump_meta_info.mmu_log + minidump_meta_info.mmu_log_len) {
		minidump_meta_info.mmu_log_len = minidump_meta_info.mmu_log_len + MMU_FILE_ENTRY_LEN;
		minidump_meta_info.cur_mmuinfo_offset = (uintptr_t)minidump_meta_info.mmu_log + minidump_meta_info.mmu_log_len;
	} else {
		minidump_meta_info.cur_mmuinfo_offset = (uintptr_t)minidump_meta_info.mmu_log + minidump_meta_info.mmu_log_len;
	}
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	return 0;
}
/*
* Function: store_module_info
* Description: Add module name and virtual address information
* to a metadata file 'MODULE_INFO.txt' at the specified offset.
* Useful for post processing with the collected dumps.
*
* @param: [in] address - Virtual address of Dump segment
*		[in] type - Type associated with the Dump segment
*		[in] name - name associated with the Dump segment.
*		If set to NULL,enrty is not written to the file
*
* Return: 0 on success, -ENOBUFS on failure
*/
int minidump_store_module_info(const char *name ,const unsigned long va,
					const unsigned long pa, enum minidump_tlv_type type)
{

	char substring[METADATA_FILE_ENTRY_LEN];
	char *mod_name;
	int ret_val = 0;
	unsigned long flags;

	if (!tlv_msg.msg_buffer) {
		return -ENOBUFS;
	}

	/* Check for Metadata file overflow */
	if ((minidump_meta_info.cur_modinfo_offset == (uintptr_t)minidump_meta_info.mod_log + minidump_meta_info.mod_log_len) &&
		(minidump_meta_info.mod_log_len + METADATA_FILE_ENTRY_LEN >= METADATA_FILE_SZ)) {
		pr_err("\nMINIDUMP Metadata file overflow error");
		return 0;
	}

	/*
	* Check for valid minidump_meta_info.cur_modinfo_offset value. Ensure
	* that the offset is not NULL and is within bounds
	* of the Metadata file.
	*/
	if ((!(void *)(uintptr_t)minidump_meta_info.cur_modinfo_offset) ||
		(minidump_meta_info.cur_modinfo_offset < (uintptr_t)minidump_meta_info.mod_log) ||
		(minidump_meta_info.cur_modinfo_offset + METADATA_FILE_ENTRY_LEN >=
		((uintptr_t)minidump_meta_info.mod_log + METADATA_FILE_SZ))) {
		pr_err("\nMINIDUMP Metadata file offset error");
		return  -ENOBUFS;
	}

	/* Check for valid name */
	if (!name)
		return 0;

	mod_name = kstrndup(name, strlen(name), GFP_ATOMIC);

	if (!mod_name)
		return 0;

	/* Truncate name if name is greater than 28 char */
	if (strlen(mod_name) > NAME_LEN) {
		mod_name[NAME_LEN] = '\0';
	}

	if (type == QCA_WDT_LOG_DUMP_TYPE_LEVEL1_PT || type == QCA_WDT_LOG_DUMP_TYPE_DMESG ||
	    type == QCA_WDT_LOG_DUMP_TYPE_TEXT_DATA_TAIL) {
		ret_val = snprintf(substring, METADATA_FILE_ENTRY_LEN,
		"\n%s pa=%lx", mod_name, (unsigned long)pa);
	} else if (type == QCA_WDT_LOG_DUMP_TYPE_MOD_DEBUGFS) {
		ret_val = snprintf(substring, METADATA_FILE_ENTRY_LEN,
		"\nDFS %s pa=%lx", mod_name, (unsigned long)pa);
	} else {
		ret_val = snprintf(substring, METADATA_FILE_ENTRY_LEN,
		"\n%s va=%lx", mod_name, va);
	}

	/* Check for Metadatafile overflow */
	if (minidump_meta_info.mod_log_len + METADATA_FILE_ENTRY_LEN >=  METADATA_FILE_SZ) {
		kfree(mod_name);
		return -ENOBUFS;
	}

	spin_lock_irqsave(&tlv_msg.spinlock, flags);
	memset((void *)(uintptr_t)minidump_meta_info.cur_modinfo_offset, '\0', METADATA_FILE_ENTRY_LEN);
	snprintf((char *)(uintptr_t)minidump_meta_info.cur_modinfo_offset, METADATA_FILE_ENTRY_LEN, "%s", substring);

	if (minidump_meta_info.cur_modinfo_offset == (uintptr_t)minidump_meta_info.mod_log + minidump_meta_info.mod_log_len) {
		minidump_meta_info.mod_log_len = minidump_meta_info.mod_log_len + METADATA_FILE_ENTRY_LEN;
		minidump_meta_info.cur_modinfo_offset = (uintptr_t)minidump_meta_info.mod_log + minidump_meta_info.mod_log_len;
	} else {
		minidump_meta_info.cur_modinfo_offset = (uintptr_t)minidump_meta_info.mod_log + minidump_meta_info.mod_log_len;
	}
	spin_unlock_irqrestore(&tlv_msg.spinlock, flags);
	kfree(mod_name);
	return 0;
}

/*
 * ctx_save_setup_uio_regions - Setup UIO reserved memory regions for minidump
 * @pdev: Platform device pointer
 *
 * This function fetches three UIO reserved memory regions from device tree
 * and adds them to minidump segments for crash dump collection.
 *
 * Return: 0 on success (errors are logged but don't stop execution)
 */
static int ctx_save_setup_uio_regions(void)
{
	struct device_node *np;
	void __iomem *base_addr;
	struct reserved_mem *rmem;
	u64 size;
	int ret;
	int i;

	const struct {
		const char *compatible;
		const char *name;
	} uio_regions[] = {
		{"qcom,debug-uio-firmware", "UIO_FIRMWARE"},
		{"qcom,debug-uio-host", "UIO_HOST"},
		{"qcom,debug-uio-nss", "UIO_NSS"}
	};

	for (i = 0; i < ARRAY_SIZE(uio_regions); i++) {
		np = of_find_compatible_node(NULL, NULL, uio_regions[i].compatible);
		if (!np) {
			pr_err("%s : %s dt node does not exist\n",
				__func__, uio_regions[i].name);
			continue;
		}

		rmem = of_reserved_mem_lookup(np);
		if (!rmem) {
			pr_err("%s : failed to get %s reserved memory\n",
				__func__, uio_regions[i].name);
			of_node_put(np);
			continue;
		}

		size = rmem->size;

		pr_err("%s : %s base=0x%llx size=0x%llx\n",
			__func__, uio_regions[i].name,
			(u64)rmem->base, (u64)size);

		base_addr = ioremap(rmem->base, size);
		if (!base_addr) {
			pr_err("%s : %s ioremap failed\n",
				__func__, uio_regions[i].name);
			of_node_put(np);
			continue;
		}

		ret = minidump_fill_segments_internal((uint64_t)(uintptr_t)base_addr,
						      size,
						      QCA_WDT_LOG_DUMP_TYPE_MOD,
						      uio_regions[i].name,
						      MINIDUMP_CRASH_TYPE_DEFAULT);
		if (ret) {
			pr_err("Failed to add %s to minidump: %d\n",
				uio_regions[i].name, ret);
		}

		of_node_put(np);
	}

	return 0;
}

static int ctx_save_fill_vmstat_tlv(void)
{
	int ret;

	ret = minidump_fill_segments_internal((u64)(uintptr_t)vm_zone_stat,
			sizeof(vm_zone_stat),
			QCA_WDT_LOG_DUMP_TYPE_MOD, "vm_zone_stat",
			MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret)
		return ret;

	ret = minidump_fill_segments_internal((u64)(uintptr_t)vm_node_stat,
			sizeof(vm_node_stat),
			QCA_WDT_LOG_DUMP_TYPE_MOD, "vm_node_stat",
			MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret)
		return ret;

	ret = minidump_fill_segments_internal((u64)(uintptr_t)&_totalram_pages,
			sizeof(_totalram_pages),
			QCA_WDT_LOG_DUMP_TYPE_MOD, "totalram_pages",
			MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret)
		return ret;

	ret = minidump_fill_segments_internal((u64)(uintptr_t)&contig_page_data,
			sizeof(contig_page_data),
			QCA_WDT_LOG_DUMP_TYPE_MOD, "contig_page_data",
			MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret)
		return ret;

	return 0;
}
#endif /* CONFIG_QCA_MINIDUMP */

#ifdef CONFIG_QCA_MINIDUMP
#if IS_ENABLED(CONFIG_RPMSG_QCOM_GLINK)
static int minidump_fill_glink_segments(void)
{
	u64 glinkintr_base_addr = 0, glinkintr_size = 0;
	u64 glinkintrindex_base_addr = 0, glinkintrindex_size = 0;
	u64 glinksend_base_addr = 0, glinksend_size = 0;
	u64 glinksendindex_base_addr = 0, glinksendindex_size = 0;
	u64 glink_work_base_addr = 0, glink_work_size = 0;
	u64 glinkworkindex_base_addr = 0, glinkworkindex_size = 0;
	u64 glinkwork_schedule_base_addr = 0, glinkwork_schedule_size = 0;
	u64 glinkwork_sche_index_base_addr = 0, glinkwork_sche_index_size = 0;
	u64 glinkwork_cancel_base_addr = 0, glinkwork_cancel_size = 0;
	u64 glinkwork_cancel_index_base_addr = 0, glinkwork_cancel_index_size = 0;
	int ret_val = 0;

	minidump_get_glinkintr(&glinkintr_base_addr, &glinkintr_size, &glinkintrindex_base_addr,
			       &glinkintrindex_size);
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkintr_base_addr, glinkintr_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkintr",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkintrindex_base_addr,
						  glinkintrindex_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkintrindex",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	minidump_get_glinksend(&glinksend_base_addr, &glinksend_size, &glinksendindex_base_addr,
			       &glinksendindex_size);
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinksend_base_addr, glinksend_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinksend",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinksendindex_base_addr,
						  glinksendindex_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinksendindex",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	minidump_get_glink_work(&glink_work_base_addr, &glink_work_size, &glinkworkindex_base_addr,
				&glinkworkindex_size);
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glink_work_base_addr, glink_work_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glink_work",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkworkindex_base_addr,
						  glinkworkindex_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkworkindex",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	minidump_get_glinkwork_schedule(&glinkwork_schedule_base_addr, &glinkwork_schedule_size,
					&glinkwork_sche_index_base_addr, &glinkwork_sche_index_size);
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkwork_schedule_base_addr,
						  glinkwork_schedule_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkwork_schedule",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkwork_sche_index_base_addr,
						  glinkwork_sche_index_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkwork_sche_index",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}


	minidump_get_glinkwork_cancel(&glinkwork_cancel_base_addr, &glinkwork_cancel_size,
				      &glinkwork_cancel_index_base_addr, &glinkwork_cancel_index_size);
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkwork_cancel_base_addr,
						  glinkwork_cancel_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkwork_cancel",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)glinkwork_cancel_index_base_addr,
						  glinkwork_cancel_index_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "glinkwork_cancel_index",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	return ret_val;
}
#endif /* CONFIG_RPMSG_QCOM_GLINK */

#if IS_ENABLED(CONFIG_QCOM_SMP2P)
static int minidump_fill_smp2p_segments(void)
{
	u64 smp2pintr_base_addr = 0, smp2pintr_size = 0;
	u64 smp2pintrindex_addr = 0, smp2pintrindex_size = 0;
	int ret_val = 0;

	minidump_get_smp2pintr(&smp2pintr_base_addr, &smp2pintr_size,
			       &smp2pintrindex_addr, &smp2pintrindex_size);
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)smp2pintr_base_addr,
						  smp2pintr_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "smp2pintr",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)smp2pintrindex_addr,
						  smp2pintrindex_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "smp2pintrindex",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	return ret_val;
}
#endif /* CONFIG_QCOM_SMP2P */

#endif /* CONFIG_QCA_MINIDUMP */
/*
* Function: ctx_save_fill_log_dump_tlv
* Description: Add 'static' dump segments - uname, demsg,
* page global directory, linux buffer and metadata text
* file to the global crashdump buffer
*
*
* Return: 0 on success, -ENOBUFS on failure
*/
static int ctx_save_fill_log_dump_tlv(void)
{
	struct new_utsname *uname;
	int ret_val;

#ifdef CONFIG_QCA_MINIDUMP
	struct minidump_tlv_info pagetable_tlv_info;
	struct minidump_tlv_info log_buf_info;
	struct minidump_tlv_info linux_banner_info;
	struct task_struct *procd;
	minidump_meta_info.mod_log_len = 0;
	struct minidump_tlv_info dmesg_tail_lpos;
	minidump.hdr.num_seg = 0;
	minidump_meta_info.cur_modinfo_offset = (uintptr_t)minidump_meta_info.mod_log;
	minidump_meta_info.mmu_log_len = 0;
	minidump_meta_info.cur_mmuinfo_offset = (uintptr_t)minidump_meta_info.mmu_log;
	INIT_LIST_HEAD(&metadata_list.list);
#endif /* CONFIG_QCA_MINIDUMP */
	uname = utsname();

	if (minidump_version_lvl != 2) {
		ret_val = ctx_save_add_tlv(QCA_WDT_LOG_DUMP_TYPE_UNAME,
					   sizeof(*uname),
					   (unsigned char *)uname);
	} else {

		struct minidump_tlv_info uname_tlv;

		uname_tlv.start = (uint64_t)(uintptr_t)__pa(uname);
		uname_tlv.size = sizeof(*uname);
		uname_tlv.crashtype = MINIDUMP_CRASH_TYPE_DEFAULT;

		ret_val = ctx_save_add_tlv(QCA_WDT_LOG_DUMP_TYPE_UNAME,
					   sizeof(uname_tlv),
					   (unsigned char *)&uname_tlv);
	}
	if (ret_val)
		return ret_val;
#ifdef CONFIG_QCA_MINIDUMP
	else
		minidump_update_crashtype_stats(MINIDUMP_CRASH_TYPE_DEFAULT, true);
#endif

#ifdef CONFIG_QCA_MINIDUMP
	minidump_get_dmesg_read_info(&dmesg_tail_lpos.start, &dmesg_tail_lpos.size);
	ret_val = minidump_fill_segments_internal(dmesg_tail_lpos.start,
						  dmesg_tail_lpos.size,
						  QCA_WDT_LOG_DUMP_TYPE_TEXT_DATA_TAIL,
						  "DMESG_READ", MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val)
		return ret_val;

	minidump_get_log_buf_info(&log_buf_info.start, &log_buf_info.size);
	uint64_t log_buf_size_phys = minidump_virt_to_phys(log_buf_info.size);
	if (!log_buf_size_phys) {
		pr_err("Minidump: Failed to convert log_buf_info.size virtual address to physical\n");
		return -EINVAL;
	}
	ret_val = minidump_fill_segments_internal(log_buf_info.start, log_buf_size_phys,
						  QCA_WDT_LOG_DUMP_TYPE_DMESG, "DMESG",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d \n", ret_val);
		return ret_val;
	}

	minidump_get_pgd_info(&pagetable_tlv_info.start, &pagetable_tlv_info.size);
	ret_val = minidump_fill_segments_internal(pagetable_tlv_info.start, pagetable_tlv_info.size,
						  QCA_WDT_LOG_DUMP_TYPE_LEVEL1_PT, "PGD",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	minidump_get_linux_buf_info(&linux_banner_info.start, &linux_banner_info.size);
	ret_val = minidump_fill_segments_internal(linux_banner_info.start, linux_banner_info.size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "linux_banner",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	uint64_t mod_log_len_phys = minidump_virt_to_phys((uint64_t)(uintptr_t)&minidump_meta_info.mod_log_len);
	if (!mod_log_len_phys) {
		pr_err("Minidump: Failed to convert mod_log_len virtual address to physical\n");
		return -EINVAL;
	}
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)minidump_meta_info.mod_log,
						  mod_log_len_phys,
						  QCA_WDT_LOG_DUMP_TYPE_MOD_INFO, "mod_info",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	uint64_t mmu_log_len_phys = minidump_virt_to_phys((uint64_t)(uintptr_t)&minidump_meta_info.mmu_log_len);
	if (!mmu_log_len_phys) {
		pr_err("Minidump: Failed to convert mmu_log_len virtual address to physical\n");
		return -EINVAL;
	}
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)minidump_meta_info.mmu_log,
						  mmu_log_len_phys,
						  QCA_WDT_LOG_DUMP_TYPE_MMU_INFO, "mmu_info",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)tz_diag_addr_va, 3 * SZ_4K,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "TZ_DIAG",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)imem_base_add, imem_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "IMEM",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}
	ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)smem_base_addr, smem_size,
						  QCA_WDT_LOG_DUMP_TYPE_MOD, "SMEM",
						  MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}

#if IS_ENABLED(CONFIG_RPMSG_QCOM_GLINK)
	ret_val = minidump_fill_glink_segments();
	if (ret_val) {
		pr_err("Minidump: minidump_fill_glink_segments failed %d\n", ret_val);
		return ret_val;
	}
#endif /* CONFIG_RPMSG_QCOM_GLINK */

#if IS_ENABLED(CONFIG_QCOM_SMP2P)
	ret_val = minidump_fill_smp2p_segments();
	if (ret_val) {
		pr_err("Minidump: minidump_fill_smp2p_segments failed %d\n", ret_val);
		return ret_val;
	}
#endif /* CONFIG_QCOM_SMP2P */

	/* Setup UIO reserved memory regions for minidump */
	ret_val = ctx_save_setup_uio_regions();
	if (ret_val) {
		pr_err("Minidump: failed to setup UIO regions: %d\n", ret_val);
		return ret_val;
	}

	ret_val = ctx_save_fill_vmstat_tlv();
	if (ret_val)
		pr_err("Minidump: failed to add vmstat info: %d\n", ret_val);

	/*
	 * rcu_read_lock required by find_task_by_pid_ns(); PID 1 task_struct
	 * is never freed so the pointer stays valid after the lock is dropped.
	 */
	rcu_read_lock();
	procd = find_task_by_pid_ns(1, &init_pid_ns);
	rcu_read_unlock();

	if (procd) {
		ret_val = minidump_fill_segments_internal((uint64_t)(uintptr_t)procd,
				sizeof(struct task_struct),
				QCA_WDT_LOG_DUMP_TYPE_MOD, "procd",
				MINIDUMP_CRASH_TYPE_DEFAULT);
		if (ret_val)
			pr_err("Minidump: failed to add procd task_struct: %d\n",
			       ret_val);
	} else {
		pr_warn("Minidump: procd (PID 1) not found, skipping\n");
	}

#endif /* CONFIG_QCA_MINIDUMP */
	if (tlv_msg.cur_msg_buffer_pos >=
		tlv_msg.msg_buffer + tlv_msg.len)
	return -ENOBUFS;

	return 0;
}

/*
* Function: minidump_dump_modules
* Description: Add module structure of modules to the Metadata list.
* Also include a subset of kernel module list in the Metadata list due to T32 limitaion
*
* T32 Limitation: T32 scripts expect to parse the module list from
* the list head , and allows loading of specific modules only if it
* is included in this list. Instead of dumping each node of the complete
* kernel module list ( which is very large and will take up a lot of TLVs ),
* dump only a subset of the list that is required to load the modules.
*
* @param: none
*
* Return: NOTIFY_DONE on success, -ENOMEM on failure
*/
#ifdef CONFIG_QCA_MINIDUMP
int minidump_dump_modules(void)
{

	struct module *mod;
	struct minidump_tlv_info module_tlv_info;
	int ret_val;
	int module_count = 0;
	int index = 0;

	/*
	 * Note : The below module addition change will be removed after Host changes deployed
	 */
	int ret = 0;

	ret = minidump_traverse_module_list("qca_ol");
	ret = minidump_traverse_module_list("wifi_3_0");
	ret = minidump_traverse_module_list("umac");
	ret = minidump_traverse_module_list("qdf");
	ret = minidump_traverse_module_list("monitor");

	/*Dump list head*/
	module_tlv_info.start = (uintptr_t)minidump_modules;
	module_tlv_info.size = sizeof(struct list_head);
	ret_val = minidump_fill_segments_internal(module_tlv_info.start,
			module_tlv_info.size, QCA_WDT_LOG_DUMP_TYPE_MOD, "mod_list_head",
			MINIDUMP_CRASH_TYPE_DEFAULT);
	if (ret_val) {
		pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
		return ret_val;
	}
	list_for_each_entry_rcu(mod, minidump_modules, list) {

		pr_debug("\n Dumping %s\n", mod->name);
		if (mod->state != MODULE_STATE_LIVE)
			continue;
		index = 0;
		while (minidump_module_list[index] && index <= minidump_modules_count) {
			if (!strcmp(minidump_module_list[index], mod->name)) {
				module_count++;
				break;
			}
			index++;
		}

		module_tlv_info.start = (uintptr_t)mod;
		module_tlv_info.size = sizeof(struct module);
		ret_val = minidump_fill_segments_internal(module_tlv_info.start,
							  module_tlv_info.size,
							  QCA_WDT_LOG_DUMP_TYPE_MOD, mod->name,
							  MINIDUMP_CRASH_TYPE_DEFAULT);
		if (ret_val) {
			pr_err("Minidump: Crashdump buffer is full %d\n", ret_val);
			return ret_val;
		}
		if (module_count == minidump_modules_count)
			return NOTIFY_DONE;
	}
	return NOTIFY_DONE;
}

static int wlan_modinfo_panic_handler(struct notifier_block *this,
				unsigned long event, void *ptr)
{
	int ret;
	int count = 0;
	struct minidump_metadata_list *cur_node;
	struct list_head *pos;

	if (!tlv_msg.msg_buffer) {
		pr_err("\n Minidump: Crashdump buffer is empty");
		return NOTIFY_OK;
	}

	ret = minidump_dump_modules();
	if (ret)
		pr_err("Minidump: Error dumping modules: %d", ret);

	pr_debug("\n Minidump: Size of Metadata file = %ld", minidump_meta_info.mod_log_len);
	pr_debug("\n Minidump: Printing out contents of Metadata list");

	list_for_each(pos, &metadata_list.list) {
		count ++;
		cur_node = list_entry(pos, struct minidump_metadata_list, list);
		if (cur_node->va != 0) {
			if (cur_node->name != NULL)
				pr_debug(" %s [%lx] size=%lx ---> ", cur_node->name,
					 cur_node->va, cur_node->size);
			else
				pr_debug(" un-named [%lx] size=%lx ---> ",
					 cur_node->va, cur_node->size);
		}
	}
	pr_debug("\n Minidump: # nodes in the Metadata list = %d", count);
	pr_debug("\n Minidump: Size of node in Metadata list = %ld\n",
		 (unsigned long)sizeof(struct minidump_metadata_list));

	return NOTIFY_DONE;
}

/*
* Function: wlan_module_notify_exit
*
* Description: Remove module information from metadata list
* when module is unloaded. This ensures the Module/MMU metadata
* files are updated when TLVs are invlaidated.
*
* Return: 0
*/
static int wlan_module_notify_exit(struct notifier_block *self, unsigned long val, void *data) {
	struct module *mod = data;

	if (val == MODULE_STATE_GOING) {
	/* Remove module info TLV from metadata list and invalidate entires in Metadata files*/
		minidump_remove_segments((const uint64_t)(uintptr_t)mod);
	}
	return 0;
}

struct notifier_block wlan_module_exit_nb = {
    .notifier_call = wlan_module_notify_exit,
};

static struct notifier_block wlan_panic_nb = {
	.notifier_call  = wlan_modinfo_panic_handler,
};
#endif /* CONFIG_QCA_MINIDUMP */

static int ctx_save_panic_handler(struct notifier_block *nb,
				  unsigned long event, void *ptr)
{
	tlv_msg.is_panic = true;
	return NOTIFY_DONE;
}

static struct notifier_block panic_nb = {
	.notifier_call = ctx_save_panic_handler,
};

/*
 * ctx_save_restart_handler - Restart handler to clear DLOAD magic
 * @nb: Notifier block
 * @action: Restart action
 * @data: Restart command data
 *
 * This handler is called during kernel_restart() (including sysrq 'b')
 * to ensure DLOAD magic is cleared before reboot, preventing the system
 * from entering download/crashdump mode.
 *
 * Priority is set to 130 (higher than PSCI's 129) to ensure this runs
 * before the actual reboot.
 *
 * Return: NOTIFY_DONE
 */
static int ctx_save_restart_handler(struct notifier_block *nb,
				    unsigned long action, void *data)
{
	/* Only clear download mode for clean (non-panic) restarts */
	if (!tlv_msg.is_panic) {
		qcom_scm_set_download_mode(false);
		pr_debug("ctx-save: DLOAD magic cleared during clean restart\n");
	} else {
		pr_debug("ctx-save: panic in progress, preserving DLOAD magic\n");
	}

	return NOTIFY_DONE;
}

static struct notifier_block restart_nb = {
	.notifier_call = ctx_save_restart_handler,
	.priority = 130,
};

/*
 * ctx_save_setup_tmel_log_buf - Allocate and setup TMEL buffer
 * @pdev: Platform device pointer
 * @pdata: Platform-specific configuration data
 * @tmel_buffer: Pointer to store allocated TMEL buffer
 *
 * This function allocates TMEL buffer for platforms that have platform data
 * configured and writes its physical address to the appropriate register.
 * Returns success if platform data is not available (not an error condition).
 *
 * Return: 0 on success, negative error code on failure
 */
static int ctx_save_setup_tmel_log_buf(struct platform_device *pdev,
				       const struct ctx_save_platform_data *pdata,
				       void **tmel_buffer)
{
	void __iomem *reg_addr = NULL;
	int ret;

	/* Return success if platform data is not available */
	if (!pdata || !pdata->tmel_buffer_size || !pdata->tmel_log_buffer_reg_addr)
		return 0;

	*tmel_buffer = (void *)__get_dma_pages(GFP_KERNEL,
					       get_order(pdata->tmel_buffer_size));
	if (!*tmel_buffer) {
		dev_err(&pdev->dev, "Failed to allocate TMEL buffer\n");
		return -ENOMEM;
	}

	tmel_dump_addr = virt_to_phys(*tmel_buffer);

	/* Validate physical address */
	if (!tmel_dump_addr || !virt_addr_valid(*tmel_buffer)) {
		dev_err(&pdev->dev,
			"Invalid physical address for TMEL buffer: phys=0x%llx\n",
			(u64)tmel_dump_addr);
		ret = -EINVAL;
		goto err_free_tmel;
	}

	/* Ensure address fits in 32-bit register */
	if (tmel_dump_addr > 0xFFFFFFFF) {
		dev_err(&pdev->dev,
			"TMEL physical address 0x%llx exceeds 32-bit range\n",
			(u64)tmel_dump_addr);
		ret = -EINVAL;
		goto err_free_tmel;
	}

	dev_dbg(&pdev->dev,
		"TMEL buffer allocated: virt=0x%lx phys=0x%llx size=%u\n",
		(unsigned long)*tmel_buffer, (u64)tmel_dump_addr,
		pdata->tmel_buffer_size);

	/* Map and write TMEL buffer address to register */
	reg_addr = ioremap(pdata->tmel_log_buffer_reg_addr, 4);
	if (!reg_addr) {
		dev_err(&pdev->dev, "Failed to map register at 0x%x\n",
			pdata->tmel_log_buffer_reg_addr);
		ret = -ENOMEM;
		goto err_free_tmel;
	}

	writel(tmel_dump_addr, reg_addr);

	/* Validate write operation */
	if (readl(reg_addr) != tmel_dump_addr) {
		dev_warn(&pdev->dev,
			 "TMEL register write verification failed at 0x%x: expected 0x%llx, read 0x%x\n",
			 pdata->tmel_log_buffer_reg_addr, (u64)tmel_dump_addr, readl(reg_addr));
	}

	dev_dbg(&pdev->dev,
		"TMEL buffer address written to register at 0x%x\n",
		pdata->tmel_log_buffer_reg_addr);
	iounmap(reg_addr);

	return 0;

err_free_tmel:
	free_pages((unsigned long)*tmel_buffer, get_order(pdata->tmel_buffer_size));
	*tmel_buffer = NULL;
	return ret;
}

/*
 * ctx_save_setup_tlv_buf - Allocate and setup TLV buffer
 * @pdev: Platform device pointer
 * @pdata: Platform-specific configuration data
 *
 * This function allocates TLV buffer for platforms that have platform data
 * configured and writes its physical address to IMEM location.
 * Returns success if platform data is not available (not an error condition).
 *
 * Return: 0 on success, negative error code on failure
 */
static int ctx_save_setup_tlv_buf(struct platform_device *pdev,
				  const struct ctx_save_platform_data *pdata)
{
	void *tlv_buffer = NULL;
	void __iomem *tlv_imem_addr = NULL;
	phys_addr_t tlv_phy_addr;
	int ret;

	/* Return success if platform data is not available */
	if (!pdata || !pdata->tlv_buffer_size || !pdata->tlv_buffer_addr)
		return 0;

	tlv_buffer = (void *)__get_dma_pages(GFP_KERNEL,
					     get_order(pdata->tlv_buffer_size));
	if (!tlv_buffer) {
		dev_err(&pdev->dev, "Failed to allocate TLV buffer\n");
		return -ENOMEM;
	}

	tlv_phy_addr = virt_to_phys(tlv_buffer);

	/* Validate physical address */
	if (!tlv_phy_addr || !virt_addr_valid(tlv_buffer)) {
		dev_err(&pdev->dev,
			"Invalid physical address for TLV buffer: phys=0x%llx\n",
			(u64)tlv_phy_addr);
		ret = -EINVAL;
		goto err_free_tlv;
	}

	/* Ensure address fits in 32-bit register */
	if (tlv_phy_addr > 0xFFFFFFFF) {
		dev_err(&pdev->dev,
			"TLV physical address 0x%llx exceeds 32-bit range\n",
			(u64)tlv_phy_addr);
		ret = -EINVAL;
		goto err_free_tlv;
	}

	dev_dbg(&pdev->dev,
		"TLV buffer allocated: virt=0x%lx phys=0x%llx size=%u\n",
		(unsigned long)tlv_buffer, (u64)tlv_phy_addr,
		pdata->tlv_buffer_size);

	/* Store TLV buffer physical address in IMEM */
	tlv_imem_addr = ioremap(pdata->tlv_buffer_addr, 4);
	if (!tlv_imem_addr) {
		dev_err(&pdev->dev,
			"Failed to map TLV IMEM location at 0x%x\n",
			pdata->tlv_buffer_addr);
		ret = -ENOMEM;
		goto err_free_tlv;
	}

	writel(tlv_phy_addr, tlv_imem_addr);

	/* Validate write operation */
	if (readl(tlv_imem_addr) != tlv_phy_addr) {
		dev_warn(&pdev->dev,
			 "TLV IMEM write verification failed at 0x%x: expected 0x%llx, read 0x%x\n",
			 pdata->tlv_buffer_addr, (u64)tlv_phy_addr, readl(tlv_imem_addr));
	}

	dev_dbg(&pdev->dev, "TLV buffer address written to IMEM at 0x%x\n",
		pdata->tlv_buffer_addr);
	iounmap(tlv_imem_addr);

	/* Update tlv_msg to use the new TLV buffer */
	tlv_msg.msg_buffer = tlv_buffer;
	tlv_msg.cur_msg_buffer_pos = tlv_msg.msg_buffer;
	tlv_msg.len = pdata->tlv_buffer_size;

	return 0;

err_free_tlv:
	free_pages((unsigned long)tlv_buffer, get_order(pdata->tlv_buffer_size));
	return ret;
}

static int ctx_save_probe(struct platform_device *pdev)
{
	void *scm_regsave;
	struct device_node *of_node = pdev->dev.of_node;
	const struct ctx_save_platform_data *pdata;
	size_t tlv_msg_offset = 0;
#ifdef CONFIG_QCA_MINIDUMP
	struct device_node *node;
	struct device_node *imem_np;
	struct device_node *smem_np;
	static u64 tz_diag_addr;
	struct reserved_mem *rmem;
	struct resource imem;
	struct dentry *dbg_dir, *dbg_file;
#endif /* CONFIG_QCA_MINIDUMP */
	int ret;
	void *tmel_buffer = NULL;
	u32 regsave_size;

	/* Get platform-specific data from of_device_id table */
	pdata = of_device_get_match_data(&pdev->dev);
	if (pdata)
		regsave_size = pdata->regsave_size;
	else
		regsave_size = CRASHDUMP_PAGE_SIZE;

	scm_regsave = (void *)__get_dma_pages(GFP_KERNEL,
					      get_order(regsave_size));

	if (!scm_regsave) {
		dev_err(&pdev->dev, "Failed to allocate regsave buffer\n");
		return -ENOMEM;
	}

	dev_dbg(&pdev->dev, "Regsave buffer allocated: size=%u\n",
		regsave_size);

	ret = qcom_scm_regsave(scm_regsave, regsave_size);

	if (ret) {
		pr_err("Setting register save address failed.\n"
		       "Registers won't be dumped on a dog bite\n");
		goto err_free_regsave;
	}

#ifdef CONFIG_QCA_MINIDUMP
	imem_np = of_parse_phandle(of_node, "qcom,imem", 0);

	if (!imem_np) {
		dev_err(&pdev->dev, "%s : imem dt node does not exist\n", __func__);
		return -ENODEV;
	}

	ret = of_address_to_resource(imem_np, 0, &imem);
	if (ret)
		dev_err(&pdev->dev, "%s : imem node not found\n", __func__);

	imem_base_add = devm_ioremap(&pdev->dev, imem.start, resource_size(&imem));

	if (!imem_base_add)
		dev_err(&pdev->dev, "%s : imem ioremap failed\n", __func__);

	imem_size = resource_size(&imem);
	memcpy_fromio(&tz_diag_addr, imem_base_add + IPQ_TZLOG_DIAG_OFFSET, 4);
	of_node_put(imem_np);
	tz_diag_addr_va = ioremap(tz_diag_addr, 3 * SZ_4K);

	smem_np = of_find_compatible_node(NULL, NULL, "qcom,smem");

	if (!smem_np) {
		dev_err(&pdev->dev, "%s : smem dt node does not exist\n", __func__);
		return -ENODEV;
	}
	smem_base_addr = of_iomap(smem_np, 0);

	if (!smem_base_addr) {
		dev_err(&pdev->dev, "%s : smem offset mapping failed\n", __func__);
		return -ENOMEM;
	}
	rmem = of_reserved_mem_lookup(smem_np);

	if (rmem)
		smem_size = rmem->size;
	else
		dev_err(&pdev->dev, "%s : failed to get smemm size\n", __func__);

	of_node_put(smem_np);

	node = of_parse_phandle(of_node, "memory-region", 0);
	if (node) {
		dump2mem_info.rsvd_mem = of_reserved_mem_lookup(node);
		if (!dump2mem_info.rsvd_mem)
			pr_warn("Minidump: rsvd region is not specified \n");
		else {
			INIT_DELAYED_WORK(&dump2mem_info.work,
					dump2mem_workfn);

			/* kickstart worker after 50 secs */
			schedule_delayed_work(&dump2mem_info.work,
					msecs_to_jiffies(50000));
		}
	}
#endif /* CONFIG_QCA_MINIDUMP */

	spin_lock_init(&tlv_msg.spinlock);
	of_property_read_u32(of_node, "minidump-level", &minidump_version_lvl);

	/* Call setup functions unconditionally - they return success if pdata is not available */
	ret = ctx_save_setup_tmel_log_buf(pdev, pdata, &tmel_buffer);
	if (ret < 0) {
		dev_err(&pdev->dev, "TMEL buffer setup failed, continuing without it\n");
		tmel_buffer = NULL;
	}

	ret = ctx_save_setup_tlv_buf(pdev, pdata);
	if (ret < 0)
		dev_err(&pdev->dev, "TLV buffer setup failed, continuing without it\n");

	/* If buffers were not allocated (not IPQ5210/IPQ9650), use existing flow */
	if (!tlv_msg.msg_buffer) {
		/* For other platforms, use existing flow */
		if (minidump_version_lvl != 2)
			tlv_msg_offset = 500 * SZ_1K;
		else
			tlv_msg_offset = 489 * SZ_1K;

		tlv_msg.msg_buffer = scm_regsave + tlv_msg_offset;
		tlv_msg.cur_msg_buffer_pos = tlv_msg.msg_buffer;
		tlv_msg.len = CRASHDUMP_PAGE_SIZE - tlv_msg_offset;
	}

	ret = ctx_save_fill_log_dump_tlv();
	/* if failed, we still return 0 because it should not
	 * affect the boot flow. The return value 0 does not
	 * necessarily indicate success in this function.
	 */
	if (ret) {
		pr_err("log dump initialization failed\n");
		goto err_cleanup_dma;
	}

	ret = atomic_notifier_chain_register(&panic_notifier_list, &panic_nb);
	if (ret)
		dev_err(&pdev->dev,
			"Failed to register panic notifier\n");

	/* Register restart handler to clear DLOAD magic during sysrq-triggered reboots */
	ret = register_restart_handler(&restart_nb);
	if (ret)
		dev_err(&pdev->dev,
			"Failed to register restart handler\n");

#ifdef CONFIG_QCA_MINIDUMP
	ret = register_module_notifier(&wlan_module_exit_nb);
	if (ret)
		dev_err(&pdev->dev, "Failed to register WLAN  module exit notifier\n");

	ret = atomic_notifier_chain_register(&panic_notifier_list,
				&wlan_panic_nb);
	if (ret)
		dev_err(&pdev->dev,
			"Failed to register panic notifier for WLAN module info\n");
	dbg_dir = debugfs_create_dir("ctx-save", NULL);
	if (IS_ERR_OR_NULL(dbg_dir)) {
		dev_warn(&pdev->dev, "Failed to create ctx-save debugfs dir: %ld\n",
			 PTR_ERR(dbg_dir));
	} else {
		dbg_file = debugfs_create_file("minidump", 0200, dbg_dir, NULL,
					       &ctx_save_debugfs_fops);
		if (IS_ERR_OR_NULL(dbg_file)) {
			dev_warn(&pdev->dev, "Failed to create minidump debugfs entry: %ld\n",
				 PTR_ERR(dbg_file));
			debugfs_remove(dbg_dir);
		}
	}
#endif /* CONFIG_QCA_MINIDUMP */
	return 0;

err_cleanup_dma:
	if (pdata && pdata->tlv_buffer_size && tlv_msg.msg_buffer) {
		free_pages((unsigned long)tlv_msg.msg_buffer,
			   get_order(pdata->tlv_buffer_size));
		tlv_msg.msg_buffer = NULL;
	}

	/*
	 * Don't free TMEL buffer here - it's independent and was successfully set up.
	 * TMEL buffer will remain allocated for crash dump functionality.
	 * scm_regsave is already registered with firmware, don't free it either.
	 */
	return 0;

err_free_regsave:
	/* Free scm_regsave only if qcom_scm_regsave failed */
	free_pages((unsigned long)scm_regsave, get_order(regsave_size));
	return ret;
}

/*
 * Crash dump memory split up details for IPQ5332 and IPQ5424 as below.
 * 300K for TME-L Crashdump
 * 8K for regsave
 * 181K is unused currently and can be used based on future needs.
 * 23K is used for crashdump TLV buffer for Minidump feature.
 *
 * get_order function returns the next higher order as output,
 *
 * The memory is allocated using alloc_pages, hence it will be in
 * power of 2. The unused memory is the result of using alloc_pages.
 * As we need contigous memory for > 256K we have to use alloc_pages.
 *
 *		-----------------
 *		|               |
 *		|      300K     |
 *		|    TMEL ctxt  |
 *		|               |
 *		-----------------
 *		|     8K        |
 *		|    regsave    |
 *		|               |
 *		-----------------
 *		|               |
 *		|     181K      |
 *		|    Unused     |
 *		|               |
 *		-----------------
 *		|     23 K      |
 *		|   TLV Buffer  |
 *		 ---------------
 *
 */

/* Crash dump memory split up details for IPQ9574 as below
 * Allocating 300K for TME-L Crashdump
 * 80K for regsave
 * 3K for DCC Memory
 * 106K is unused currently and can be used based on future needs.
 * 23K is used for crashdump TLV buffer for Minidump feature.
 * get_order function returns the next higher order as output,
 *
 * The memory is allocated using alloc_pages, hence it will be in
 * power of 2. The unused memory is the result of using alloc_pages.
 * As we need contigous memory for > 256K we have to use alloc_pages.
 *
 *		-----------------
 *		|		|
 *		|      300K	|
 *		|    TMEL ctxt  |
 *		|               |
 *		|               |
 *		-----------------
 *		|     80K       |
 *		|    regsave    |
 *		|               |
 *		-----------------
 *		|    3K - DCC   |
 *		-----------------
 *		|               |
 *		|     106K      |
 *		|    Unused     |
 *		|               |
 *		-----------------
 *		|     23 K      |
 *		|   TLV Buffer  |
 *		-----------------
 */

/* Platform-specific configuration data for IPQ5210 */
static const struct ctx_save_platform_data ipq5210_data = {
	.tmel_buffer_size = 0x20000,        /* 128KB */
	.tmel_log_buffer_reg_addr = 0x8600BE4,
	.tlv_buffer_size = 0x5C00,          /* 23KB */
	.tlv_buffer_addr = 0x8600758,
	.regsave_size = 0x10000,            /* 64KB */
};

/* Platform-specific configuration data for IPQ9650 */
static const struct ctx_save_platform_data ipq9650_data = {
	.tmel_buffer_size = 0x20000,        /* 128KB */
	.tmel_log_buffer_reg_addr = 0x1967004,
	.tlv_buffer_size = 0x5C00,          /* 23KB */
	.tlv_buffer_addr = 0x8600758,
	.regsave_size = 0x40000,            /* 256KB */
};

static const struct of_device_id ctx_save_of_table[] = {
	{
		.compatible = "qti,ctxt-save-ipq5210",
		.data = &ipq5210_data,
	},
	{
		.compatible = "qti,ctxt-save-ipq5332",
	},
	{
		.compatible = "qti,ctxt-save-ipq5424",
	},
	{
		.compatible = "qti,ctxt-save-ipq9574",
	},
	{
		.compatible = "qti,ctxt-save-ipq9650",
		.data = &ipq9650_data,
	},
	{}
};

static struct platform_driver ctx_save_driver = {
	.probe = ctx_save_probe,
	.driver = {
		.name = "qti_ctx_save_driver",
		.of_match_table = ctx_save_of_table,
		/* Hide sysfs bind/unbind: no .remove, probe setup can't be undone */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(ctx_save_driver);

MODULE_DESCRIPTION("QTI context save driver for storing cpu regs, etc");
MODULE_LICENSE("GPL v2");
