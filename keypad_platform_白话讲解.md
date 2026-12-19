# platform 版驱动 · 白话讲解（照着讲 30 分钟）

## 一句话开头

「这个项目和上一个密码锁驱动功能完全一样，但我把它从**裸字符设备**改成了 **platform 驱动**。区别不在功能，在于——**硬件信息写在哪、谁负责初始化**。」

## 1. 先看裸版的问题（2 分钟）

裸版驱动里有一行：

```c
#define GPIO_BASE_PHYS 0xE0200000
```

这就是 S5PV210 的 GPIO 物理地址，**写死在驱动代码里**。

问题来了：
- 换一块板子，GPIO 地址变了 → **要改驱动源码、重新编译**
- 板子上有两个一样的键盘（不同地址）→ 驱动没法处理，因为地址写死了
- 硬件描述和驱动逻辑搅在一起 → 不符合 Linux 的驱动模型

面试官问：「你这地址写死，换板子怎么办？」——裸版答不上来，platform 版就是答案。

## 2. platform 模型是什么（5 分钟）

Linux 把「一个硬件设备」拆成两半：

```
.platform_device  =  硬件信息（我是谁、我的地址在哪、我用哪个中断）
.platform_driver  =  驱动逻辑（怎么操作这个硬件）
```

中间有个「**platform 总线**」当红娘：
- 你注册 device，我注册 driver
- 总线拿两者的 `name` 字符串比一下，**一样就配对**
- 配对成功 → 总线自动调驱动的 `probe()` 函数，把 device 传进去

**打个比方**：
- `platform_device` 像一份简历：「我叫 s5pv210-keypad，我的 GPIO 在 0xE0200000」
- `platform_driver` 像一个岗位：「我招 s5pv210-keypad，我会操作它」
- 总线是 HR：名字对上 → 叫你来上班（`probe()`）

## 3. 代码里对应的三块（8 分钟）

**第一块：硬件描述（简历）**

```c
static struct resource keypad_resources[] = {
    [0] = { .start = 0xE0200000,
            .end   = 0xE0200000 + 0x1000 - 1,
            .flags = IORESOURCE_MEM },
};
static struct platform_device keypad_device = {
    .name  = "s5pv210-keypad",
    .resource = keypad_resources,
    .num_resources = 1,
};
```

`resource` 就是说「我占了一段内存，从 X 到 Y」。`IORESOURCE_MEM` 表示这是内存资源（也可能是 `IORESOURCE_IRQ` 中断资源）。

**第二块：驱动逻辑（岗位）**

```c
static struct platform_driver keypad_driver = {
    .probe  = keypad_probe,
    .remove = keypad_remove,
    .driver = { .name = "s5pv210-keypad" },
};
```

**注意 `.name` 必须和 device 的 `.name` 一模一样**，否则 HR（总线）配不上对，`probe()` 永远不会被调用。

**第三块：probe 函数（上班后干的活）**

```c
static int keypad_probe(struct platform_device *pdev) {
    /* 关键：地址从 device 传进来的 resource 里取，不再写死 */
    res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    gpio_base = ioremap(res->start, res->end - res->start + 1);
    ... /* 后面和裸版一样：初始化 GPIO、注册 /dev/keypad、起定时器 */
}
```

`pdev` 是总线传进来的「简历」，`platform_get_resource()` 就是从简历里读地址。这样**驱动里没有任何写死的物理地址**。

## 4. module_init 变得极简（3 分钟）

裸版：

```c
static int __init keypad_init(void) {
    ioremap(...); /* 一堆硬件初始化 */
    alloc_chrdev_region(...); /* 注册字符设备 */
    ... /* 十几行 */
}
```

platform 版：

```c
static int __init keypad_platform_init(void) {
    platform_device_register(&keypad_device);  /* 交简历 */
    platform_driver_register(&keypad_driver);  /* 挂岗位 */
    return 0;
}
```

**初始化活全挪到 probe() 了**，`module_init` 只负责「牵线搭桥」。卸载反过来：`platform_driver_unregister` + `platform_device_unregister`，总线会调 `remove()` 做清理。

## 5. 面试常问 & 怎么答（10 分钟）

**Q1：platform 总线匹配是怎么做的？**
> 最常用的是名字匹配：总线下挂的设备和驱动，比较 `device.name` 和 `driver.driver.name`，一致就调 `probe()`。还有 OF 匹配（设备树 compatible 属性）、id_table 匹配，我这个 3.0.8 老内核没设备树，用的就是名字匹配。

**Q2：为什么要分 device 和 driver？**
> 硬件描述和驱动逻辑解耦。同一款驱动可以配不同板子的 device（地址和中断不同），驱动代码不用改；而且 device 可以在 BSP 板级文件里静态定义，真正的驱动开发者只写 driver。

**Q3：probe() 什么时候被调用？**
> 注册 device 或 driver 时，总线会触发一次匹配。匹配成功就调 probe，并把 device 指针传进来。所以 `module_init` 里注册完，probe 就被执行了，不用你手动调。

**Q4：remove() 里为什么要做和 probe 相反的事？**
> probe 里申请的资源（ioremap、字符设备号、cdev、class、device、定时器）都必须在 remove 里还回去，否则 rmmod 后资源泄露，再 insmod 就失败。这也是驱动基本功。

**Q5：你这个项目比上一个多了什么可讲的？**
> 多了 Linux 驱动模型、总线-设备-驱动、platform_device/driver、resource、probe/remove 这套东西。功能没变，但展示了「我会按内核的规矩组织驱动」，而不是野路子写裸字符设备。

## 6. 收尾一句（2 分钟）

「如果只是自己玩，裸字符设备就够了；但要进内核、要上产品，就得按 platform 这套来。我这个项目就是把同一个键盘，从『能跑』升级成『符合 Linux 驱动模型』。」

---

**上板验证时多看一眼 `dmesg`**：裸版只有 `keypad: loaded`，这个版本会多出 `got resource: 0xe0200000 - 0xe0200fff` 和 `probe done`——这两行就是 platform 匹配成功的现场证据，截图留着。
