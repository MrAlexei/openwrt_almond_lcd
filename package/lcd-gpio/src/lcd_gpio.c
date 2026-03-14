#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/io.h>
#define DEVICE_NAME  "lcd_gpio"
#define PALMBUS_BASE 0x1E000000
#define MAP_SIZE     0x1000
static int lcd_gpio_mmap(struct file *file, struct vm_area_struct *vma)
{
    unsigned long size = vma->vm_end - vma->vm_start;
    if (size > MAP_SIZE) return -EINVAL;
    vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
    return remap_pfn_range(vma, vma->vm_start, PALMBUS_BASE >> PAGE_SHIFT, size, vma->vm_page_prot);
}
static const struct file_operations lcd_gpio_fops = { .owner = THIS_MODULE, .mmap = lcd_gpio_mmap };
static struct miscdevice lcd_gpio_dev = { .minor = MISC_DYNAMIC_MINOR, .name = DEVICE_NAME, .fops = &lcd_gpio_fops, .mode = 0666 };
static int __init lcd_gpio_init(void) { int r = misc_register(&lcd_gpio_dev); if (!r) pr_info("lcd_gpio: /dev/%s ready (mmap 0x%08X)\n", DEVICE_NAME, PALMBUS_BASE); return r; }
static void __exit lcd_gpio_exit(void) { misc_deregister(&lcd_gpio_dev); }
module_init(lcd_gpio_init);
module_exit(lcd_gpio_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Direct GPIO mmap for ILI9340X on Almond 3S");
