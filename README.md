# NUKE Device

一个 QEMU PCI 教学设备，模拟核弹发射控制台。完整演示 MMIO 寄存器、硬件状态机、DMA、倒计时定时器、MSI/INTx 中断。

硬件规格见 [docs/specs/nuke.rst](qemu/docs/specs/nuke.rst)。

## 文件清单

```
├── qemu/hw/misc/nuke.c         # QEMU 设备实现
├── qemu/docs/specs/nuke.rst    # 设备规格书
├── kernel/drivers/nuke/nuke.c  # Linux 内核驱动
├── kernel/drivers/nuke/Kconfig # 内核 Kconfig
├── kernel/drivers/nuke/Makefile
├── test_nuke.c                 # 用户态测试程序
└── README.md
```

## 构建集成

### QEMU

将文件放入 `qemu-10.0/` 对应路径后，修改两个文件：

`hw/misc/Kconfig` 添加：

```yaml
config NUKE
    bool
    default y if TEST_DEVICES
    depends on PCI && MSI_NONBROKEN
```

`hw/misc/meson.build` 添加一行：

```python
system_ss.add(when: 'CONFIG_NUKE', if_true: files('nuke.c'))
```

### Linux 内核

将 `kernel/drivers/nuke/` 放入内核源码 `drivers/` 目录下，然后：

`drivers/Kconfig` 末尾添加：

```
source "drivers/nuke/Kconfig"
```

`drivers/Makefile` 末尾添加：

```makefile
obj-$(CONFIG_NUKE)      += nuke/
```

启用配置后编译模块：

```sh
echo "CONFIG_NUKE=m" >> .config
make olddefconfig
make modules
```

或

```sh
make menuconfig
```

找到“Device Drivers → Nuclear Launch PCI device driver”，按"M"键选择编译成模块。
