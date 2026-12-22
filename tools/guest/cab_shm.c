// SPDX-License-Identifier: LGPL-3.0-or-later
/* cab_shm -- RAM-backed shared-memory carveout for clap-arm64-bridge.
 *
 * The RAM-backed transport (for hosts whose qemu has no ivshmem, e.g.
 * macOS) runs the whole guest RAM from a host-visible backing file
 * (-object memory-backend-file,...,share=on). This module carves the
 * shared block out of that RAM itself: it allocates a contiguous
 * region at load (so the kernel never hands those pages to anyone
 * else) and maps it into userspace through /dev/cab_shm. /dev/mem
 * cannot do this on arm64 (strict devmem refuses System RAM) and
 * memmap= is not parsed there, hence the module.
 *
 * read() on the device returns the region's physical address as
 * "0x...\n"; the guest init forwards it to the host through the ctl
 * share so the host can map the same bytes at <phys - RAM base> inside
 * its backing file. /sys/module/cab_shm/parameters/size reads back the
 * region size.
 *
 * Build against the exact kernel's headers (see
 * tools/build-guest-image.sh); CAB_SHM_REGION sets the default region
 * size in bytes. */
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/uaccess.h>
#include <asm/page.h>

#ifndef CAB_SHM_REGION
#define CAB_SHM_REGION (4 * 1024 * 1024)
#endif

static unsigned long region_size = CAB_SHM_REGION;
module_param_named(size, region_size, ulong, 0444);
MODULE_PARM_DESC(size, "carveout size in bytes (page-aligned)");

static void *region_addr; /* linear-map address of the carveout */
static phys_addr_t region_phys;

static ssize_t cab_shm_read(struct file *f, char __user *buf, size_t n,
                            loff_t *ppos)
{
    char tmp[32];
    int len = scnprintf(tmp, sizeof(tmp), "0x%llx\n",
                        (unsigned long long)region_phys);
    return simple_read_from_buffer(buf, n, ppos, tmp, len);
}

static int cab_shm_mmap(struct file *f, struct vm_area_struct *vma)
{
    unsigned long first = vma->vm_pgoff; /* in pages, cannot overflow */
    unsigned long len = vma->vm_end - vma->vm_start;
    unsigned long npages = len >> PAGE_SHIFT;
    unsigned long total = region_size >> PAGE_SHIFT;
    unsigned long i;

    /* Validate in page units with subtraction: a byte-offset sum could
     * overflow and let a wild vm_pgoff through to virt_to_page. */
    if (!len || (len & (PAGE_SIZE - 1)) || first > total ||
        npages > total - first)
        return -EINVAL;
    /* Map our own pages cacheable: the host maps the same host pages
     * through its backing file, and both CPUs stay coherent.
     * alloc_pages_exact refcounts every page, so vm_insert_page
     * accepts them all (a plain high-order alloc_pages only
     * refcounts the head page). */
    for (i = 0; i < npages; i++) {
        struct page *p = virt_to_page(region_addr + ((first + i) << PAGE_SHIFT));
        int rc = vm_insert_page(vma, vma->vm_start + (i << PAGE_SHIFT), p);
        if (rc)
            return rc;
    }
    return 0;
}

static const struct file_operations cab_shm_fops = {
    .owner = THIS_MODULE,
    .read = cab_shm_read,
    .mmap = cab_shm_mmap,
    .llseek = noop_llseek,
};

static struct miscdevice cab_shm_dev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "cab_shm",
    .fops = &cab_shm_fops,
};

static int __init cab_shm_init(void)
{
    if (!region_size || (region_size & (PAGE_SIZE - 1)))
        return -EINVAL;
    /* Physically contiguous, every page refcounted: alloc_pages_exact
     * walks order-0 allocations until it finds a contiguous run. */
    region_addr = alloc_pages_exact(region_size, GFP_KERNEL | __GFP_ZERO);
    if (!region_addr)
        return -ENOMEM;
    region_phys = virt_to_phys(region_addr);
    if (misc_register(&cab_shm_dev)) {
        free_pages_exact(region_addr, region_size);
        return -ENODEV;
    }
    pr_info("cab_shm: %lu bytes at phys 0x%llx\n", region_size,
            (unsigned long long)region_phys);
    return 0;
}

static void __exit cab_shm_exit(void)
{
    misc_deregister(&cab_shm_dev);
    free_pages_exact(region_addr, region_size);
}

module_init(cab_shm_init);
module_exit(cab_shm_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("clap-arm64-bridge RAM-backed shared-memory carveout");
