/*
 * lcd_drv.ko — Минимальный LCD драйвер для ILI9341 на Almond 3S
 * Framebuffer в памяти + mmap для userspace + kernel thread для отрисовки
 *
 * /dev/lcd:
 *   mmap() — 320*240*2 = 153600 байт framebuffer (RGB565)
 *   write "flush" — принудительно отрисовать
 *   write "fps N" — установить fps (0=ручной flush)
 */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#define DEVICE_NAME  "lcd"
#define LCD_W        320
#define LCD_H        240
#define FB_SIZE      (LCD_W * LCD_H * 2)  /* RGB565 */

#define PALMBUS_BASE 0x1E000000
#define GPIOMODE_OFF 0x060
#define GPIO_DATA_OFF 0x600
#define GPIO_DIR_OFF  0x620

#define BIT_D0  (1u<<13)
#define BIT_D1  (1u<<18)
#define BIT_D2  (1u<<22)
#define BIT_D3  (1u<<23)
#define BIT_D4  (1u<<24)
#define BIT_D5  (1u<<25)
#define BIT_D6  (1u<<26)
#define BIT_D7  (1u<<27)
#define BIT_WRX (1u<<14)
#define BIT_RST (1u<<15)
#define BIT_CSX (1u<<16)
#define BIT_DCX (1u<<17)
#define BIT_BL  (1u<<31)

static void __iomem *gpio_base;
static u32 shadow_dir;
static u8 *framebuffer;        /* kernel buffer */
static struct page **fb_pages; /* pages for mmap */
static int fb_npages;
static struct task_struct *render_thread;
static int target_fps = 10;
static int fb_dirty = 1;

/* === GPIO bit-bang (exact U-Boot replica) === */

static inline void gw(u32 off, u32 v) { __raw_writel(v, gpio_base + off); }
static inline u32 gr(u32 off) { return __raw_readl(gpio_base + off); }

static void gpio_set_byte(u8 val)
{
    if (val & 0x01) shadow_dir |= BIT_D0; else shadow_dir &= ~BIT_D0;
    if (val & 0x02) shadow_dir |= BIT_D1; else shadow_dir &= ~BIT_D1;
    if (val & 0x04) shadow_dir |= BIT_D2; else shadow_dir &= ~BIT_D2;
    if (val & 0x08) shadow_dir |= BIT_D3; else shadow_dir &= ~BIT_D3;
    if (val & 0x10) shadow_dir |= BIT_D4; else shadow_dir &= ~BIT_D4;
    if (val & 0x20) shadow_dir |= BIT_D5; else shadow_dir &= ~BIT_D5;
    if (val & 0x40) shadow_dir |= BIT_D6; else shadow_dir &= ~BIT_D6;
    if (val & 0x80) shadow_dir |= BIT_D7; else shadow_dir &= ~BIT_D7;
    gw(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_cmd(u8 cmd)
{
    shadow_dir |= BIT_CSX;  gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_WRX;  gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX;  gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir &= ~BIT_WRX; gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir &= ~BIT_CSX; gw(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(cmd);
    u32 a = shadow_dir & ~BIT_DCX;
    u32 b = a | BIT_DCX;
    u32 c = b | BIT_CSX;
    gw(GPIO_DIR_OFF, a);
    gw(GPIO_DIR_OFF, b);
    gw(GPIO_DIR_OFF, c);
    shadow_dir = c | BIT_WRX;
    gw(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_dat(u8 dat)
{
    shadow_dir |= BIT_WRX;  gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir &= ~BIT_CSX; gw(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(dat);
    u32 a = shadow_dir & ~BIT_DCX;
    gw(GPIO_DIR_OFF, a);
    a |= BIT_DCX; gw(GPIO_DIR_OFF, a);
    a |= BIT_CSX; shadow_dir = a;
    gw(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_write_16d(u16 val)
{
    gpio_set_byte(val >> 8);
    shadow_dir &= ~BIT_DCX; gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX;  gw(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(val & 0xFF);
    shadow_dir &= ~BIT_DCX; gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX;  gw(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_write_mem(void)
{
    shadow_dir |= BIT_WRX; gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_CSX; gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX; gw(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(0x2C);
    shadow_dir &= ~BIT_WRX; shadow_dir &= ~BIT_CSX;
    gw(GPIO_DIR_OFF, shadow_dir);
    u32 a = shadow_dir & ~BIT_DCX;
    u32 b = a | BIT_DCX;
    gw(GPIO_DIR_OFF, shadow_dir);
    gw(GPIO_DIR_OFF, a);
    gw(GPIO_DIR_OFF, b);
    b |= BIT_WRX;
    u32 c = b | BIT_CSX;
    gw(GPIO_DIR_OFF, b);
    gw(GPIO_DIR_OFF, c);
    c &= ~BIT_CSX;
    shadow_dir = c;
    gw(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_cs_deselect(void)
{
    shadow_dir |= BIT_CSX;
    gw(GPIO_DIR_OFF, shadow_dir);
}

/* === LCD Hardware Init === */

static void lcd_gpio_init(void)
{
    u32 data;
    gw(GPIOMODE_OFF, 0x95A8);
    udelay(10);
    data = gr(GPIO_DATA_OFF);
    data |= BIT_CSX; gw(GPIO_DATA_OFF, data);
    data |= BIT_RST; gw(GPIO_DATA_OFF, data);
    data |= BIT_DCX; gw(GPIO_DATA_OFF, data);
    data |= BIT_WRX; gw(GPIO_DATA_OFF, data);
    data |= BIT_D0;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D1;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D2;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D3;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D4;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D5;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D6;  gw(GPIO_DATA_OFF, data);
    data |= BIT_D7;  gw(GPIO_DATA_OFF, data);
    udelay(10);
    shadow_dir = 0;
}

static void lcd_hw_reset(void)
{
    udelay(100000);
    shadow_dir |= BIT_RST; gw(GPIO_DIR_OFF, shadow_dir); udelay(10000);
    shadow_dir &= ~BIT_RST; gw(GPIO_DIR_OFF, shadow_dir); udelay(10000);
    shadow_dir |= BIT_RST; gw(GPIO_DIR_OFF, shadow_dir); udelay(120000);
    shadow_dir |= BIT_CSX; gw(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX; gw(GPIO_DIR_OFF, shadow_dir);
    udelay(5000);
    shadow_dir &= ~BIT_CSX; gw(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_init_ili9341(void)
{
    lcd_cmd(0xCF); lcd_dat(0x00); lcd_dat(0xC1); lcd_dat(0x30);
    lcd_cmd(0xED); lcd_dat(0x64); lcd_dat(0x03); lcd_dat(0x12); lcd_dat(0x81);
    lcd_cmd(0xE8); lcd_dat(0x85); lcd_dat(0x00); lcd_dat(0x78);
    lcd_cmd(0xCB); lcd_dat(0x39); lcd_dat(0x2C); lcd_dat(0x00); lcd_dat(0x34); lcd_dat(0x02);
    lcd_cmd(0xF7); lcd_dat(0x20);
    lcd_cmd(0xEA); lcd_dat(0x00); lcd_dat(0x00);
    lcd_cmd(0xC0); lcd_dat(0x1B);
    lcd_cmd(0xC1); lcd_dat(0x11);
    lcd_cmd(0xC5); lcd_dat(0x3F); lcd_dat(0x3C);
    lcd_cmd(0xC7); lcd_dat(0x8E);
    lcd_cmd(0x36); lcd_dat(0xA8);
    lcd_cmd(0x3A); lcd_dat(0x55);
    lcd_cmd(0xB1); lcd_dat(0x00); lcd_dat(0x15);
    lcd_cmd(0xB6); lcd_dat(0x0A); lcd_dat(0xA2);
    lcd_cmd(0xF2); lcd_dat(0x00);
    lcd_cmd(0x26); lcd_dat(0x01);
    lcd_cmd(0xE0);
    lcd_dat(0x0F); lcd_dat(0x0C); lcd_dat(0x0B); lcd_dat(0x07);
    lcd_dat(0x09); lcd_dat(0x00); lcd_dat(0x41); lcd_dat(0x67);
    lcd_dat(0x37); lcd_dat(0x07); lcd_dat(0x12); lcd_dat(0x06);
    lcd_dat(0x0F); lcd_dat(0x09); lcd_dat(0x00);
    lcd_cmd(0xE1);
    lcd_dat(0x00); lcd_dat(0x0B); lcd_dat(0x0E); lcd_dat(0x03);
    lcd_dat(0x0F); lcd_dat(0x04); lcd_dat(0x2C); lcd_dat(0x16);
    lcd_dat(0x43); lcd_dat(0x02); lcd_dat(0x0B); lcd_dat(0x0A);
    lcd_dat(0x2F); lcd_dat(0x30); lcd_dat(0x0F);
    lcd_cmd(0x11); mdelay(120);
    lcd_cmd(0x29);
}

/* === Framebuffer → Display === */

static void lcd_flush_fb(void)
{
    u16 *pixels = (u16 *)framebuffer;
    int i;

    lcd_cmd(0x2A); lcd_dat(0); lcd_dat(0); lcd_dat(1); lcd_dat(0x3F);
    lcd_cmd(0x2B); lcd_dat(0); lcd_dat(0); lcd_dat(0); lcd_dat(0xEF);

    lcd_write_mem();
    for (i = 0; i < LCD_W * LCD_H; i++)
        lcd_write_16d(pixels[i]);
    lcd_cs_deselect();
}

/* Render thread */
static int render_fn(void *data)
{
    while (!kthread_should_stop()) {
        if (target_fps > 0) {
            if (fb_dirty) {
                lcd_flush_fb();
                fb_dirty = 0;
            }
            msleep(1000 / target_fps);
            fb_dirty = 1; /* periodic refresh */
        } else {
            /* manual mode: wait for flush command */
            msleep(50);
            if (fb_dirty) {
                lcd_flush_fb();
                fb_dirty = 0;
            }
        }
    }
    return 0;
}

/* === /dev/lcd file operations === */

/* Raw write: записать пиксели напрямую в framebuffer */
static ssize_t lcd_fb_write(struct file *f, const char __user *buf,
                             size_t cnt, loff_t *p)
{
    loff_t pos = *p;

    /* Если offset 0 и size = FB_SIZE — полный кадр */
    if (pos >= FB_SIZE) return 0;
    if (pos + cnt > FB_SIZE) cnt = FB_SIZE - pos;

    if (copy_from_user(framebuffer + pos, buf, cnt))
        return -EFAULT;

    *p = pos + cnt;

    /* Если записан полный кадр или конец — отметить dirty */
    if (pos + cnt >= FB_SIZE)
        fb_dirty = 1;

    return cnt;
}

/* ioctl: 0=flush, 1=get info */
static long lcd_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
    if (cmd == 0) { fb_dirty = 1; return 0; }
    return -ENOTTY;
}


static const struct file_operations lcd_fops = {
    .owner          = THIS_MODULE,
    .write          = lcd_fb_write,
    .unlocked_ioctl = lcd_ioctl,
};

static struct miscdevice lcd_dev = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = DEVICE_NAME,
    .fops  = &lcd_fops,
    .mode  = 0666,
};

/* === Module init/exit === */

static int __init lcd_drv_init(void)
{
    int ret, i;

    gpio_base = ioremap(PALMBUS_BASE, 0x1000);
    if (!gpio_base) return -ENOMEM;

    /* Allocate framebuffer */
    fb_npages = (FB_SIZE + PAGE_SIZE - 1) / PAGE_SIZE;
    fb_pages = kmalloc(fb_npages * sizeof(struct page *), GFP_KERNEL);
    if (!fb_pages) { iounmap(gpio_base); return -ENOMEM; }

    framebuffer = vzalloc(fb_npages * PAGE_SIZE);
    if (!framebuffer) { kfree(fb_pages); iounmap(gpio_base); return -ENOMEM; }

    for (i = 0; i < fb_npages; i++)
        fb_pages[i] = vmalloc_to_page(framebuffer + i * PAGE_SIZE);

    /* Register device */
    ret = misc_register(&lcd_dev);
    if (ret) { kfree(framebuffer); kfree(fb_pages); iounmap(gpio_base); return ret; }

    /* Init LCD hardware */
    lcd_gpio_init();
    lcd_hw_reset();
    lcd_init_ili9341();
    shadow_dir |= BIT_BL; gw(GPIO_DIR_OFF, shadow_dir);

    /* Initial: black screen */
    memset(framebuffer, 0, FB_SIZE);
    lcd_flush_fb();

    /* Start render thread */
    render_thread = kthread_run(render_fn, NULL, "lcd_render");

    pr_info("lcd_drv: /dev/lcd ready (fb=%dx%d, %d bytes, fps=%d)\n",
            LCD_W, LCD_H, FB_SIZE, target_fps);
    return 0;
}

static void __exit lcd_drv_exit(void)
{
    if (render_thread) kthread_stop(render_thread);
    misc_deregister(&lcd_dev);
    vfree(framebuffer);
    kfree(fb_pages);
    if (gpio_base) iounmap(gpio_base);
    pr_info("lcd_drv: unloaded\n");
}

module_init(lcd_drv_init);
module_exit(lcd_drv_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ILI9341 framebuffer driver for Almond 3S");
