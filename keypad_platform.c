/*
 * keypad_platform.c —— platform 总线版 4x4 矩阵键盘 + 8 位数码管驱动
 *
 * 本版与 keypad_drv.c（裸字符设备版）功能完全相同，区别在于「驱动怎么组织」：
 *   裸字符设备版：init() 里直接 ioremap 一个写死的物理地址 0xE0200000
 *   platform 版  ：硬件地址写进 platform_device 的 resource，
 *                  驱动通过 platform_get_resource() 拿地址，probe() 里再做初始化
 *
 * 这就是 Linux 驱动模型的核心：硬件描述（device）和驱动逻辑（driver）分离。
 * 换一块板子只要改 platform_device 的 resource，驱动代码不动。
 *
 * 硬件（MINI210 / S5PV210）：
 *   行 GPH3[0:3] 输出，列 GPH2[0:3] 输入上拉，数码管 CLK/DATA = GPH2[4]/[5]
 *   GPIO 基址 0xE0200000
 *
 * 用户接口 /dev/keypad 与裸版一致：
 *   read() 阻塞等一个按键（1 字节 ASCII）；write() 显示数字；ioctl(CLEAR) 清屏
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/uaccess.h>
#include <linux/timer.h>
#include <linux/wait.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/ioctl.h>
#include <linux/kdev_t.h>
#include <linux/platform_device.h>

/* ---------------- 硬件描述：这部分将来换板子只改这里 ---------------- */
#define KEYPAD_MEM_START 0xE0200000UL
#define KEYPAD_MEM_SIZE  0x1000

#define GPH2CON_OFF 0x0C40
#define GPH2DAT_OFF 0x0C44
#define GPH2PUD_OFF 0x0C48
#define GPH3CON_OFF 0x0C60
#define GPH3DAT_OFF 0x0C64
#define GPH3PUD_OFF 0x0C68

#define BIT_CLK   4
#define BIT_DATA  5
#define KEYPAD_IOC_CLEAR  _IO('K', 1)

/* platform_device 携带的硬件资源：一段内存（GPIO 寄存器） */
static struct resource keypad_resources[] = {
    [0] = {
        .start = KEYPAD_MEM_START,
        .end   = KEYPAD_MEM_START + KEYPAD_MEM_SIZE - 1,
        .flags = IORESOURCE_MEM,
    },
};

/* platform_device 必须带 release 回调，否则 rmmod 时内核报
 * "Device ... does not have a release() function" 警告 */
static void keypad_device_release(struct device *dev)
{
}

static struct platform_device keypad_device = {
    .name  = "s5pv210-keypad",
    .id    = -1,
    .num_resources = ARRAY_SIZE(keypad_resources),
    .resource      = keypad_resources,
    .dev = {
        .release = keypad_device_release,
    },
};

/* ---------------- 驱动私有状态 ---------------- */
static void __iomem *gpio_base;
static void __iomem *gph2con, *gph2dat, *gph2pud;
static void __iomem *gph3con, *gph3dat, *gph3pud;

static const unsigned char ledbuf[10] = {
    0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f
};
static const char keymap[4][4] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'}
};

static dev_t dev_id;
static struct cdev keypad_cdev;
static struct class *keypad_class;
static struct device *keypad_dev;

#define RING_SIZE 16
static char ring_buf[RING_SIZE];
static int ring_r, ring_w, ring_cnt;
static DEFINE_SPINLOCK(keypad_lock);
static DECLARE_WAIT_QUEUE_HEAD(key_wq);

static int disp[8] = {0, 0, 0, 0, 0, 0, 0, 0};

static struct timer_list scan_timer;
static char cand_key;
static int  cand_cnt;
static char last_key;

/* ---------------- 硬件操作 ---------------- */
/* 调用者必须已持有 keypad_lock */
static void keypad_show_locked(void)
{
    int k, i;
    unsigned char code;
    u32 v;

    for (k = 8; k > 0; k--) {
        code = (disp[k - 1] >= 0) ? ledbuf[disp[k - 1]] : 0x00;
        for (i = 0; i < 8; i++) {
            v = readl(gph2dat);
            v &= ~(1 << BIT_CLK);
            writel(v, gph2dat);

            v = readl(gph2dat);
            if (code & (0x80 >> i))
                v |= (1 << BIT_DATA);
            else
                v &= ~(1 << BIT_DATA);
            writel(v, gph2dat);

            v = readl(gph2dat);
            v |= (1 << BIT_CLK);
            writel(v, gph2dat);
            udelay(2);
        }
    }
}

/* 调用者必须已持有 keypad_lock */
static char keypad_scan_locked(void)
{
    int r, c;
    u32 rowbits, v;

    for (r = 0; r < 4; r++) {
        rowbits = 0x0f & ~(1 << r);
        v = readl(gph3dat);
        writel((v & ~0x0f) | rowbits, gph3dat);
        udelay(60);

        for (c = 0; c < 4; c++) {
            if (((readl(gph2dat) >> c) & 1) == 0) {
                v = readl(gph3dat);
                writel(v | 0x0f, gph3dat);
                return keymap[r][c];
            }
        }
    }
    v = readl(gph3dat);
    writel(v | 0x0f, gph3dat);
    return 0;
}

static void keypad_timer_func(unsigned long data)
{
    char k;
    unsigned long flags;
    int new_event = 0;

    spin_lock_irqsave(&keypad_lock, flags);
    k = keypad_scan_locked();

    if (k == cand_key) {
        if (cand_cnt < 10)
            cand_cnt++;
    } else {
        cand_key = k;
        cand_cnt = 0;
    }

    if (cand_key) {
        /* 连续 3 次一致（≈30ms）且和上次按下的键不同 → 上报一次 */
        if (cand_cnt >= 3 && cand_key != last_key) {
            last_key = cand_key;
            ring_buf[ring_w] = cand_key;
            ring_w = (ring_w + 1) % RING_SIZE;
            if (ring_cnt < RING_SIZE)
                ring_cnt++;
            new_event = 1;
        }
    } else if (cand_cnt >= 8) {
        /* 松手确认：连续 8 次(≈80ms)无键才允许下次触发，滤掉触点抖动 */
        last_key = 0;
    }
    spin_unlock_irqrestore(&keypad_lock, flags);

    if (new_event)
        wake_up_interruptible(&key_wq);

    mod_timer(&scan_timer, jiffies + msecs_to_jiffies(10));
}

/* ---------------- 字符设备接口（与裸版一致） ---------------- */
static ssize_t keypad_read(struct file *filp, char __user *ubuf,
                           size_t count, loff_t *ppos)
{
    char k;
    unsigned long flags;
    int ret;

    if (count == 0)
        return 0;

    if (filp->f_flags & O_NONBLOCK) {
        spin_lock_irqsave(&keypad_lock, flags);
        if (ring_cnt == 0) {
            spin_unlock_irqrestore(&keypad_lock, flags);
            return -EAGAIN;
        }
        k = ring_buf[ring_r];
        ring_r = (ring_r + 1) % RING_SIZE;
        ring_cnt--;
        spin_unlock_irqrestore(&keypad_lock, flags);
        if (copy_to_user(ubuf, &k, 1))
            return -EFAULT;
        return 1;
    }

    /*
     * wait_event 的唤醒与取数据之间没有锁，可能被另一个读者抢先取空；
     * 所以拿到锁后必须再检查一次 ring_cnt，空了就回去继续等。
     */
    for (;;) {
        ret = wait_event_interruptible(key_wq, ring_cnt > 0);
        if (ret)
            return -ERESTARTSYS;

        spin_lock_irqsave(&keypad_lock, flags);
        if (ring_cnt > 0) {
            k = ring_buf[ring_r];
            ring_r = (ring_r + 1) % RING_SIZE;
            ring_cnt--;
            spin_unlock_irqrestore(&keypad_lock, flags);
            break;
        }
        spin_unlock_irqrestore(&keypad_lock, flags);
    }

    if (copy_to_user(ubuf, &k, 1))
        return -EFAULT;
    return 1;
}

static ssize_t keypad_write(struct file *filp, const char __user *ubuf,
                            size_t count, loff_t *ppos)
{
    char tmp[8];
    int i, len;
    unsigned long flags;

    len = count > 8 ? 8 : (int)count;
    if (len > 0) {
        if (copy_from_user(tmp, ubuf, len))
            return -EFAULT;
    }

    spin_lock_irqsave(&keypad_lock, flags);
    for (i = 0; i < 8; i++)
        disp[i] = -1;
    for (i = 0; i < len; i++) {
        char c = tmp[len - 1 - i];
        disp[7 - i] = (c >= '0' && c <= '9') ? (c - '0') : -1;
    }
    keypad_show_locked();
    spin_unlock_irqrestore(&keypad_lock, flags);

    return count;
}

static long keypad_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    unsigned long flags;
    int i;

    if (cmd == KEYPAD_IOC_CLEAR) {
        spin_lock_irqsave(&keypad_lock, flags);
        for (i = 0; i < 8; i++)
            disp[i] = -1;
        keypad_show_locked();
        spin_unlock_irqrestore(&keypad_lock, flags);
        return 0;
    }
    return -EINVAL;
}

static int keypad_open(struct inode *inode, struct file *filp)   { return 0; }
static int keypad_release(struct inode *inode, struct file *filp) { return 0; }

static const struct file_operations keypad_fops = {
    .owner          = THIS_MODULE,
    .open           = keypad_open,
    .release        = keypad_release,
    .read           = keypad_read,
    .write          = keypad_write,
    .unlocked_ioctl = keypad_ioctl,
};

/* ---------------- platform driver：probe / remove ---------------- */
static void keypad_gpio_init(void)
{
    u32 v;

    writel(0x00001111, gph3con);        /* GPH3[0:3] 输出（行） */
    writel(0x00000000, gph3pud);
    writel(0x00110000, gph2con);        /* GPH2[0:3] 输入，GPH2[4:5] 输出 */
    writel(0x000000aa, gph2pud);        /* GPH2[0:3] 上拉 */

    v = readl(gph3dat);
    writel(v | 0x0f, gph3dat);          /* 行线空闲为高 */
}

static int keypad_probe(struct platform_device *pdev)
{
    struct resource *res;
    unsigned long flags;
    int ret, i;

    /* 关键：从 platform_device 拿硬件资源，而不是写死 0xE0200000 */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    if (!res) {
        dev_err(&pdev->dev, "no IORESOURCE_MEM\n");
        return -ENODEV;
    }
    dev_info(&pdev->dev, "got resource: 0x%08x - 0x%08x\n",
             (unsigned int)res->start, (unsigned int)res->end);

    gpio_base = ioremap(res->start, res->end - res->start + 1);
    if (!gpio_base)
        return -ENOMEM;

    gph2con = gpio_base + GPH2CON_OFF;
    gph2dat = gpio_base + GPH2DAT_OFF;
    gph2pud = gpio_base + GPH2PUD_OFF;
    gph3con = gpio_base + GPH3CON_OFF;
    gph3dat = gpio_base + GPH3DAT_OFF;
    gph3pud = gpio_base + GPH3PUD_OFF;

    keypad_gpio_init();

    spin_lock_irqsave(&keypad_lock, flags);
    for (i = 0; i < 8; i++)
        disp[i] = 0;
    keypad_show_locked();
    spin_unlock_irqrestore(&keypad_lock, flags);

    ret = alloc_chrdev_region(&dev_id, 0, 1, "keypad");
    if (ret) {
        pr_err("keypad: alloc_chrdev_region failed (%d)\n", ret);
        goto err_unmap;
    }

    cdev_init(&keypad_cdev, &keypad_fops);
    keypad_cdev.owner = THIS_MODULE;
    ret = cdev_add(&keypad_cdev, dev_id, 1);
    if (ret) {
        pr_err("keypad: cdev_add failed (%d)\n", ret);
        goto err_region;
    }

    keypad_class = class_create(THIS_MODULE, "keypad");
    if (IS_ERR(keypad_class)) {
        ret = PTR_ERR(keypad_class);
        goto err_cdev;
    }

    keypad_dev = device_create(keypad_class, NULL, dev_id, NULL, "keypad");
    if (IS_ERR(keypad_dev)) {
        ret = PTR_ERR(keypad_dev);
        goto err_class;
    }

    setup_timer(&scan_timer, keypad_timer_func, 0);
    mod_timer(&scan_timer, jiffies + msecs_to_jiffies(10));

    dev_info(&pdev->dev, "probe done, major=%d minor=%d, /dev/keypad ready\n",
             MAJOR(dev_id), MINOR(dev_id));
    return 0;

err_class:
    class_destroy(keypad_class);
err_cdev:
    cdev_del(&keypad_cdev);
err_region:
    unregister_chrdev_region(dev_id, 1);
err_unmap:
    iounmap(gpio_base);
    return ret;
}

static int keypad_remove(struct platform_device *pdev)
{
    dev_info(&pdev->dev, "remove\n");
    del_timer_sync(&scan_timer);
    device_destroy(keypad_class, dev_id);
    class_destroy(keypad_class);
    cdev_del(&keypad_cdev);
    unregister_chrdev_region(dev_id, 1);
    iounmap(gpio_base);
    return 0;
}

static struct platform_driver keypad_driver = {
    .probe  = keypad_probe,
    .remove = keypad_remove,
    .driver = {
        .name = "s5pv210-keypad",   /* 与 platform_device.name 必须一致才会 match */
        .owner = THIS_MODULE,
    },
};

/* module_init 只做一件事：把 device 和 driver 注册到 platform 总线，
 * 总线匹配成功后由它调用 probe() */
static int __init keypad_platform_init(void)
{
    int ret;

    ret = platform_device_register(&keypad_device);
    if (ret)
        return ret;

    ret = platform_driver_register(&keypad_driver);
    if (ret)
        platform_device_unregister(&keypad_device);
    return ret;
}

static void __exit keypad_platform_exit(void)
{
    platform_driver_unregister(&keypad_driver);
    platform_device_unregister(&keypad_device);
}

module_init(keypad_platform_init);
module_exit(keypad_platform_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("lab");
MODULE_DESCRIPTION("S5PV210 keypad driver based on platform bus");
