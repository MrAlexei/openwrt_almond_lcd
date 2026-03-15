/*
 * lcd_drv.c — ILI9341 LCD + SX8650 Touch для Almond 3S
 * DIR bit-bang, точная копия логики оригинального U-Boot
 */

#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/i2c.h>
#include <linux/kthread.h>
#include <linux/sched.h>

#define DEVICE_NAME "lcd"
#define PALMBUS_BASE    0x1E000000
#define GPIOMODE_OFF    0x060
#define GPIO_DATA_OFF   0x600
#define GPIO_DIR_OFF    0x620

#define BIT_D0    (1u << 13)
#define BIT_D1    (1u << 18)
#define BIT_D2    (1u << 22)
#define BIT_D3    (1u << 23)
#define BIT_D4    (1u << 24)
#define BIT_D5    (1u << 25)
#define BIT_D6    (1u << 26)
#define BIT_D7    (1u << 27)
#define BIT_WRX   (1u << 14)
#define BIT_RST   (1u << 15)
#define BIT_CSX   (1u << 16)
#define BIT_DCX   (1u << 17)
#define BIT_BL    (1u << 31)

static void __iomem *base;
static u32 shadow_dir;
static struct i2c_client *touch_client;
static struct task_struct *touch_thread;
static int current_color_idx;

static inline void reg_w(u32 off, u32 v) { __raw_writel(v, base + off); }
static inline u32 reg_r(u32 off) { return __raw_readl(base + off); }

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
    reg_w(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_cmd(u8 cmd)
{
    shadow_dir |= BIT_CSX;  reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_WRX;  reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX;  reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir &= ~BIT_WRX; reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir &= ~BIT_CSX; reg_w(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(cmd);
    u32 a = shadow_dir & ~BIT_DCX;
    u32 b = a | BIT_DCX;
    u32 c = b | BIT_CSX;
    reg_w(GPIO_DIR_OFF, a);
    reg_w(GPIO_DIR_OFF, b);
    reg_w(GPIO_DIR_OFF, c);
    shadow_dir = c | BIT_WRX;
    reg_w(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_dat(u8 dat)
{
    shadow_dir |= BIT_WRX;  reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir &= ~BIT_CSX; reg_w(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(dat);
    u32 a = shadow_dir & ~BIT_DCX;
    reg_w(GPIO_DIR_OFF, a);
    a |= BIT_DCX; reg_w(GPIO_DIR_OFF, a);
    a |= BIT_CSX; shadow_dir = a;
    reg_w(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_write_16d(u16 val)
{
    gpio_set_byte(val >> 8);
    shadow_dir &= ~BIT_DCX; reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX;  reg_w(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(val & 0xFF);
    shadow_dir &= ~BIT_DCX; reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX;  reg_w(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_write_mem(void)
{
    shadow_dir |= BIT_WRX; reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_CSX; reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX; reg_w(GPIO_DIR_OFF, shadow_dir);
    gpio_set_byte(0x2C);
    shadow_dir &= ~BIT_WRX; shadow_dir &= ~BIT_CSX;
    reg_w(GPIO_DIR_OFF, shadow_dir);
    u32 a = shadow_dir & ~BIT_DCX;
    u32 b = a | BIT_DCX;
    reg_w(GPIO_DIR_OFF, shadow_dir);
    reg_w(GPIO_DIR_OFF, a);
    reg_w(GPIO_DIR_OFF, b);
    b |= BIT_WRX;
    u32 c = b | BIT_CSX;
    reg_w(GPIO_DIR_OFF, b);
    reg_w(GPIO_DIR_OFF, c);
    c &= ~BIT_CSX;
    shadow_dir = c;
    reg_w(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_cs_deselect(void)
{
    shadow_dir |= BIT_CSX;
    reg_w(GPIO_DIR_OFF, shadow_dir);
}

static void lcd_set_window(u16 x0, u16 y0, u16 x1, u16 y1)
{
    lcd_cmd(0x2A); lcd_dat(x0>>8); lcd_dat(x0&0xFF); lcd_dat(x1>>8); lcd_dat(x1&0xFF);
    lcd_cmd(0x2B); lcd_dat(y0>>8); lcd_dat(y0&0xFF); lcd_dat(y1>>8); lcd_dat(y1&0xFF);
}

static void lcd_fill_rect(u16 x, u16 y, u16 w, u16 h, u16 color)
{
    int i, total = w * h;
    lcd_set_window(x, y, x+w-1, y+h-1);
    lcd_write_mem();
    for (i = 0; i < total; i++)
        lcd_write_16d(color);
    lcd_cs_deselect();
}

static void lcd_fill(u16 color)
{
    lcd_fill_rect(0, 0, 320, 240, color);
}

/* Шрифт 5x7 — компактный, влезет на 320px */
static const u8 font5x7[][5] = {
    [0]  = {0x00,0x00,0x00,0x00,0x00}, /* space */
    [1]  = {0x00,0x00,0x5F,0x00,0x00}, /* ! */
    [13] = {0x20,0x40,0x45,0x48,0x30}, /* - */
    [15] = {0x00,0x60,0x60,0x00,0x00}, /* . */
    [17] = {0x7F,0x49,0x49,0x49,0x36}, /* B */
    [22] = {0x3E,0x41,0x41,0x41,0x22}, /* G */
    [23] = {0x36,0x49,0x49,0x49,0x36}, /* 8->unused */
    [30] = {0x7F,0x09,0x19,0x29,0x46}, /* R */
    [32] = {0x26,0x49,0x49,0x49,0x32}, /* S */
    [33] = {0x01,0x01,0x7F,0x01,0x01}, /* T */
    [36] = {0x63,0x14,0x08,0x14,0x63}, /* W */
};

/* Полная ASCII таблица 5x7 */
static const u8 ascii5x7[96][5] = {
    {0x00,0x00,0x00,0x00,0x00}, /* 32 space */
    {0x00,0x00,0x5F,0x00,0x00}, /* 33 ! */
    {0x00,0x07,0x00,0x07,0x00}, /* 34 " */
    {0x14,0x7F,0x14,0x7F,0x14}, /* 35 # */
    {0x24,0x2A,0x7F,0x2A,0x12}, /* 36 $ */
    {0x23,0x13,0x08,0x64,0x62}, /* 37 % */
    {0x36,0x49,0x55,0x22,0x50}, /* 38 & */
    {0x00,0x05,0x03,0x00,0x00}, /* 39 ' */
    {0x00,0x1C,0x22,0x41,0x00}, /* 40 ( */
    {0x00,0x41,0x22,0x1C,0x00}, /* 41 ) */
    {0x14,0x08,0x3E,0x08,0x14}, /* 42 * */
    {0x08,0x08,0x3E,0x08,0x08}, /* 43 + */
    {0x00,0x50,0x30,0x00,0x00}, /* 44 , */
    {0x08,0x08,0x08,0x08,0x08}, /* 45 - */
    {0x00,0x60,0x60,0x00,0x00}, /* 46 . */
    {0x20,0x10,0x08,0x04,0x02}, /* 47 / */
    {0x3E,0x51,0x49,0x45,0x3E}, /* 48 0 */
    {0x00,0x42,0x7F,0x40,0x00}, /* 49 1 */
    {0x42,0x61,0x51,0x49,0x46}, /* 50 2 */
    {0x21,0x41,0x45,0x4B,0x31}, /* 51 3 */
    {0x18,0x14,0x12,0x7F,0x10}, /* 52 4 */
    {0x27,0x45,0x45,0x45,0x39}, /* 53 5 */
    {0x3C,0x4A,0x49,0x49,0x30}, /* 54 6 */
    {0x01,0x71,0x09,0x05,0x03}, /* 55 7 */
    {0x36,0x49,0x49,0x49,0x36}, /* 56 8 */
    {0x06,0x49,0x49,0x29,0x1E}, /* 57 9 */
    {0x00,0x36,0x36,0x00,0x00}, /* 58 : */
    {0x00,0x56,0x36,0x00,0x00}, /* 59 ; */
    {0x08,0x14,0x22,0x41,0x00}, /* 60 < */
    {0x14,0x14,0x14,0x14,0x14}, /* 61 = */
    {0x00,0x41,0x22,0x14,0x08}, /* 62 > */
    {0x02,0x01,0x51,0x09,0x06}, /* 63 ? */
    {0x32,0x49,0x79,0x41,0x3E}, /* 64 @ */
    {0x7E,0x11,0x11,0x11,0x7E}, /* 65 A */
    {0x7F,0x49,0x49,0x49,0x36}, /* 66 B */
    {0x3E,0x41,0x41,0x41,0x22}, /* 67 C */
    {0x7F,0x41,0x41,0x22,0x1C}, /* 68 D */
    {0x7F,0x49,0x49,0x49,0x41}, /* 69 E */
    {0x7F,0x09,0x09,0x09,0x01}, /* 70 F */
    {0x3E,0x41,0x49,0x49,0x7A}, /* 71 G */
    {0x7F,0x08,0x08,0x08,0x7F}, /* 72 H */
    {0x00,0x41,0x7F,0x41,0x00}, /* 73 I */
    {0x20,0x40,0x41,0x3F,0x01}, /* 74 J */
    {0x7F,0x08,0x14,0x22,0x41}, /* 75 K */
    {0x7F,0x40,0x40,0x40,0x40}, /* 76 L */
    {0x7F,0x02,0x0C,0x02,0x7F}, /* 77 M */
    {0x7F,0x04,0x08,0x10,0x7F}, /* 78 N */
    {0x3E,0x41,0x41,0x41,0x3E}, /* 79 O */
    {0x7F,0x09,0x09,0x09,0x06}, /* 80 P */
    {0x3E,0x41,0x51,0x21,0x5E}, /* 81 Q */
    {0x7F,0x09,0x19,0x29,0x46}, /* 82 R */
    {0x46,0x49,0x49,0x49,0x31}, /* 83 S */
    {0x01,0x01,0x7F,0x01,0x01}, /* 84 T */
    {0x3F,0x40,0x40,0x40,0x3F}, /* 85 U */
    {0x1F,0x20,0x40,0x20,0x1F}, /* 86 V */
    {0x3F,0x40,0x38,0x40,0x3F}, /* 87 W */
    {0x63,0x14,0x08,0x14,0x63}, /* 88 X */
    {0x07,0x08,0x70,0x08,0x07}, /* 89 Y */
    {0x61,0x51,0x49,0x45,0x43}, /* 90 Z */
    {0x00,0x7F,0x41,0x41,0x00}, /* 91 [ */
    {0x02,0x04,0x08,0x10,0x20}, /* 92 \ */
    {0x00,0x41,0x41,0x7F,0x00}, /* 93 ] */
    {0x04,0x02,0x01,0x02,0x04}, /* 94 ^ */
    {0x40,0x40,0x40,0x40,0x40}, /* 95 _ */
    {0x00,0x01,0x02,0x04,0x00}, /* 96 ` */
    {0x20,0x54,0x54,0x54,0x78}, /* 97 a */
    {0x7F,0x48,0x44,0x44,0x38}, /* 98 b */
    {0x38,0x44,0x44,0x44,0x20}, /* 99 c */
    {0x38,0x44,0x44,0x48,0x7F}, /* 100 d */
    {0x38,0x54,0x54,0x54,0x18}, /* 101 e */
    {0x08,0x7E,0x09,0x01,0x02}, /* 102 f */
    {0x0C,0x52,0x52,0x52,0x3E}, /* 103 g */
    {0x7F,0x08,0x04,0x04,0x78}, /* 104 h */
    {0x00,0x44,0x7D,0x40,0x00}, /* 105 i */
    {0x20,0x40,0x44,0x3D,0x00}, /* 106 j */
    {0x7F,0x10,0x28,0x44,0x00}, /* 107 k */
    {0x00,0x41,0x7F,0x40,0x00}, /* 108 l */
    {0x7C,0x04,0x18,0x04,0x78}, /* 109 m */
    {0x7C,0x08,0x04,0x04,0x78}, /* 110 n */
    {0x38,0x44,0x44,0x44,0x38}, /* 111 o */
    {0x7C,0x14,0x14,0x14,0x08}, /* 112 p */
    {0x08,0x14,0x14,0x18,0x7C}, /* 113 q */
    {0x7C,0x08,0x04,0x04,0x08}, /* 114 r */
    {0x48,0x54,0x54,0x54,0x20}, /* 115 s */
    {0x04,0x3F,0x44,0x40,0x20}, /* 116 t */
    {0x3C,0x40,0x40,0x20,0x7C}, /* 117 u */
    {0x1C,0x20,0x40,0x20,0x1C}, /* 118 v */
    {0x3C,0x40,0x30,0x40,0x3C}, /* 119 w */
    {0x44,0x28,0x10,0x28,0x44}, /* 120 x */
    {0x0C,0x50,0x50,0x50,0x3C}, /* 121 y */
    {0x44,0x64,0x54,0x4C,0x44}, /* 122 z */
    {0x00,0x08,0x36,0x41,0x00}, /* 123 { */
    {0x00,0x00,0x7F,0x00,0x00}, /* 124 | */
    {0x00,0x41,0x36,0x08,0x00}, /* 125 } */
    {0x10,0x08,0x08,0x10,0x08}, /* 126 ~ */
    {0x00,0x00,0x00,0x00,0x00}, /* 127 */
};

static void lcd_draw_char5x7(u16 x, u16 y, char ch, u16 fg, u16 bg, u8 scale)
{
    int idx = ch - 32;
    const u8 *g;
    int col, row, sx, sy;

    if (idx < 0 || idx > 95) idx = 0;
    g = ascii5x7[idx];

    lcd_set_window(x, y, x + 5*scale - 1, y + 7*scale - 1);
    lcd_write_mem();
    for (row = 0; row < 7; row++)
        for (sy = 0; sy < scale; sy++)
            for (col = 0; col < 5; col++)
                for (sx = 0; sx < scale; sx++)
                    lcd_write_16d((g[col] & (1 << row)) ? fg : bg);
    lcd_cs_deselect();
}

static void lcd_print(u16 x, u16 y, const char *str, u16 fg, u16 bg, u8 scale)
{
    u16 x0 = x;
    while (*str) {
        if (*str == '\n') { y += 8 * scale; x = x0; str++; continue; }
        lcd_draw_char5x7(x, y, *str, fg, bg, scale);
        x += 6 * scale;
        str++;
    }
}

/* ====== LCD hardware init ====== */
static void lcd_gpio_init(void)
{
    u32 data;
    reg_w(GPIOMODE_OFF, 0x95A8);
    udelay(10);
    data = reg_r(GPIO_DATA_OFF);
    data |= BIT_CSX; reg_w(GPIO_DATA_OFF, data);
    data |= BIT_RST; reg_w(GPIO_DATA_OFF, data);
    data |= BIT_DCX; reg_w(GPIO_DATA_OFF, data);
    data |= BIT_WRX; reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D0;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D1;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D2;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D3;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D4;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D5;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D6;  reg_w(GPIO_DATA_OFF, data);
    data |= BIT_D7;  reg_w(GPIO_DATA_OFF, data);
    udelay(10);
    shadow_dir = 0;
}

static void lcd_hw_reset(void)
{
    udelay(100000);
    shadow_dir |= BIT_RST; reg_w(GPIO_DIR_OFF, shadow_dir); udelay(10000);
    shadow_dir &= ~BIT_RST; reg_w(GPIO_DIR_OFF, shadow_dir); udelay(10000);
    shadow_dir |= BIT_RST; reg_w(GPIO_DIR_OFF, shadow_dir); udelay(120000);
    shadow_dir |= BIT_CSX; reg_w(GPIO_DIR_OFF, shadow_dir);
    shadow_dir |= BIT_DCX; reg_w(GPIO_DIR_OFF, shadow_dir);
    udelay(5000);
    shadow_dir &= ~BIT_CSX; reg_w(GPIO_DIR_OFF, shadow_dir);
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

/* ====== SX8650 Touchscreen ====== */
#define SX8650_ADDR       0x48
#define SX8650_SOFTRESET  0xDE
#define SX8650_PENTRG     0x80

static int sx8650_init(struct i2c_client *c)
{
    u8 cmd;
    int ret;

    /* Soft reset */
    cmd = SX8650_SOFTRESET;
    ret = i2c_master_send(c, &cmd, 1);
    if (ret < 0) return ret;
    mdelay(10);

    /* Write RegTouch1 (0x03): settling=4, touchrate */
    {
        u8 buf[2] = {0x03, 0x09};
        i2c_master_send(c, buf, 2);
    }

    /* Write RegTouch0 (0x02): scantype, resolution */
    {
        u8 buf[2] = {0x02, 0x20};
        i2c_master_send(c, buf, 2);
    }

    /* Set pen trigger mode */
    cmd = SX8650_PENTRG;
    i2c_master_send(c, &cmd, 1);

    /* Manual mode: start XY conversion */
    cmd = 0xC0 | (0x01 << 4) | 0x02; /* manual, X chan, 12bit */
    i2c_master_send(c, &cmd, 1);

    return 0;
}

static int sx8650_touched(struct i2c_client *c)
{
    u8 buf[4];
    int ret;

    ret = i2c_master_recv(c, buf, 4);
    if (ret < 4) return 0;

    /* Если первый байт != 0xFF — есть данные */
    if (buf[0] == 0xFF && buf[1] == 0xFF) return 0;
    if (buf[0] == 0x00 && buf[1] == 0x00) return 0;

    return 1;
}

/* Цвета */
static const u16 colors[] = {
    0x0000, /* чёрный */
    0xF800, /* красный */
    0x07E0, /* зелёный */
    0x001F, /* синий */
    0xFFE0, /* жёлтый */
    0xF81F, /* пурпурный */
    0x07FF, /* голубой */
    0x18E3, /* тёмно-серый */
};
#define NUM_COLORS 8

static void draw_splash(u16 bg)
{
    u16 fg1 = (bg == 0xFFFF) ? 0x0000 : 0xFFFF;
    u16 fg2 = (bg == 0xFFE0) ? 0x001F : 0xFFE0;

    lcd_fill(bg);
    /* scale=3: 6*3=18px на символ, "by sublimity" = 12 chars = 216px, x=(320-216)/2=52 */
    lcd_print(52, 80, "by sublimity", fg1, bg, 3);
    /* "For OpenWRT" = 11 chars = 198px, x=(320-198)/2=61 */
    lcd_print(61, 110 + 24, "For OpenWRT", fg2, bg, 3);
    /* мелкий текст внизу */
    lcd_print(80, 200, "Tap to change color", fg1, bg, 1);
}

/* Touch polling */
static int touch_poll_fn(void *data)
{
    int was_touched = 0;

    while (!kthread_should_stop()) {
        if (touch_client) {
            int t = sx8650_touched(touch_client);
            if (t && !was_touched) {
                current_color_idx = (current_color_idx + 1) % NUM_COLORS;
                draw_splash(colors[current_color_idx]);
                pr_info("lcd_drv: tap! color=%d\n", current_color_idx);
            }
            was_touched = t;
        }
        msleep(100);
    }
    return 0;
}

/* write handler */
static ssize_t lcd_write_handler(struct file *f, const char __user *buf, size_t cnt, loff_t *p)
{
    char cmd[64];
    size_t len = min(cnt, sizeof(cmd)-1);
    if (copy_from_user(cmd, buf, len)) return -EFAULT;
    cmd[len] = 0;
    if (len > 0 && cmd[len-1] == '\n') cmd[len-1] = 0;

    if (!strcmp(cmd,"red"))       lcd_fill(0xF800);
    else if (!strcmp(cmd,"green"))  lcd_fill(0x07E0);
    else if (!strcmp(cmd,"blue"))   lcd_fill(0x001F);
    else if (!strcmp(cmd,"white"))  lcd_fill(0xFFFF);
    else if (!strcmp(cmd,"black"))  lcd_fill(0x0000);
    else if (!strcmp(cmd,"splash")) draw_splash(0x0000);
    return cnt;
}

static const struct file_operations lcd_fops = { .owner=THIS_MODULE, .write=lcd_write_handler };
static struct miscdevice lcd_dev = { .minor=MISC_DYNAMIC_MINOR, .name=DEVICE_NAME, .fops=&lcd_fops, .mode=0666 };

static int __init lcd_drv_init(void)
{
    struct i2c_adapter *adap;
    int ret;

    base = ioremap(PALMBUS_BASE, 0x1000);
    if (!base) return -ENOMEM;

    ret = misc_register(&lcd_dev);
    if (ret) { iounmap(base); return ret; }

    lcd_gpio_init();
    lcd_hw_reset();
    lcd_init_ili9341();
    shadow_dir |= BIT_BL; reg_w(GPIO_DIR_OFF, shadow_dir);

    current_color_idx = 0;
    draw_splash(0x0000);

    /* SX8650 */
    adap = i2c_get_adapter(0);
    if (adap) {
        struct i2c_board_info info = { I2C_BOARD_INFO("sx8650", SX8650_ADDR) };
        touch_client = i2c_new_client_device(adap, &info);
        if (!IS_ERR(touch_client)) {
            if (sx8650_init(touch_client) == 0) {
                touch_thread = kthread_run(touch_poll_fn, NULL, "lcd_touch");
                pr_info("lcd_drv: touch OK\n");
            } else {
                i2c_unregister_device(touch_client);
                touch_client = NULL;
            }
        } else {
            touch_client = NULL;
        }
        i2c_put_adapter(adap);
    }

    pr_info("lcd_drv: ready, touch=%s\n", touch_client ? "yes" : "no");
    return 0;
}

static void __exit lcd_drv_exit(void)
{
    if (touch_thread) kthread_stop(touch_thread);
    if (touch_client) i2c_unregister_device(touch_client);
    misc_deregister(&lcd_dev);
    if (base) iounmap(base);
}

module_init(lcd_drv_init);
module_exit(lcd_drv_exit);
MODULE_LICENSE("GPL");
