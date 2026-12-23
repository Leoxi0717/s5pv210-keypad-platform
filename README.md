# S5PV210 矩阵键盘驱动 · platform 总线版

基于 **FriendlyARM MINI210（S5PV210，Cortex-A8）+ Linux 3.0.8-FriendlyARM**。
这是「驱动三件套」第 1 个：**把裸字符设备版改造成 platform 驱动模型**。

## 这个项目和裸字符设备版有什么区别

| | 裸字符设备版（keypad_drv.c） | platform 版（本仓库） |
|---|---|---|
| GPIO 地址从哪来 | 驱动里写死 `0xE0200000` | `platform_device` 的 `resource` 提供，驱动用 `platform_get_resource()` 取 |
| 初始化在哪 | `module_init` 里直接做 | `probe()` 里做，由总线匹配成功后回调 |
| 卸载在哪 | `module_exit` 里直接做 | `remove()` 里做 |
| 换一块板子 | 改驱动源码 | 只改 `platform_device` 的 resource，驱动不动 |
| 面试能讲什么 | 字符设备、等待队列、定时器消抖 | 上面全部 **+ 驱动模型、总线-设备-驱动、probe/remove、资源管理** |

**一句话**：功能一模一样，但「硬件描述」和「驱动逻辑」分开了。这是 Linux 驱动的基本功。

## 核心代码（30 秒看懂）

```c
/* 硬件描述：换板子只改这里 */
static struct resource keypad_resources[] = {
    [0] = { .start = 0xE0200000, .end = 0xE0200000 + 0x1000 - 1,
            .flags = IORESOURCE_MEM },
};
static struct platform_device keypad_device = {
    .name = "s5pv210-keypad", .id = -1,
    .num_resources = ARRAY_SIZE(keypad_resources),
    .resource = keypad_resources,
};

/* 驱动逻辑：probe 里取资源、初始化 */
static int keypad_probe(struct platform_device *pdev) {
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    gpio_base = ioremap(res->start, res->end - res->start + 1);
    ... /* 注册字符设备、建 /dev/keypad、起定时器 */
}

static struct platform_driver keypad_driver = {
    .probe = keypad_probe, .remove = keypad_remove,
    .driver = { .name = "s5pv210-keypad" },   /* name 一致才 match */
};
```

**匹配机制**：内核 platform 总线拿 `device.name` 和 `driver.driver.name` 字符串比较，一样就调 `probe()`。这就是「总线-设备-驱动」模型。

## 功能（与裸版完全一致）

- `/dev/keypad` 字符设备：`read()` 阻塞等按键（返回 1 字节 ASCII）、`write()` 数码管显示、`ioctl(KEYPAD_IOC_CLEAR)` 清屏
- 10ms 定时器扫描 + 连续 3 次一致消抖（≈30ms）
- 测试程序 `test_keypad`：6 位密码锁，密码 **123456**，`*` 清空、`A` 退格、`#` 确认

## 编译

```sh
export ARCH=arm CROSS_COMPILE=arm-linux-
make            # 生成 keypad_platform.ko
make app        # 生成 test_keypad（静态链接）
```

依赖：`~/kbuild/linux-3.0.8`（已用 `mini210_linux_defconfig` 全编过，有 `Module.symvers`）、arm-linux-gcc 4.5.1。
模块 vermagic：`3.0.8-FriendlyARM preempt mod_unload ARMv7`。

## 上板运行

```sh
insmod keypad_platform.ko
dmesg | tail -8       # 应看到 "got resource: 0xe0200000 - 0xe0200fff" 和 "probe done"
ls -l /dev/keypad     # 没有就 mknod /dev/keypad c <major> 0
./test_keypad
# 按 1 → key=1 n=1/6，数码管亮 1；输 123456 + # → OK! unlock
rmmod keypad_platform # dmesg 应看到 "remove"
```

**面试加分点**：`dmesg` 里那两行 `got resource` 和 `probe done` 就是 platform 匹配成功的证据，比裸版多出来的可讲内容。

## 编译产物（已验证）

- `keypad_platform.ko`（114756 B）— 2026-12-22 在虚拟机编译，**零警告**
- `test_keypad`（612464 B，静态链接）
- vermagic：`3.0.8-FriendlyARM preempt mod_unload ARMv7`，与板子内核一致

## 目录

```
keypad_platform.c              platform 版驱动
keypad_platform_白话讲解.md     30 分钟讲解提纲
test_keypad.c                  用户态密码锁测试（与裸版共用）
keypad_platform.ko             编译好的模块
test_keypad                    编译好的测试程序
Makefile                       编译脚本
README.md                      本文件
```
