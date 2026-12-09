# ch341-i2c-sht45

CH341A USB 转 I2C 适配器驱动，以及 Sensirion SHT45 温湿度传感器的 hwmon 驱动。

两个模块都不依赖内核自带的 `ch341`：那个只是串口驱动，不提供 I2C 适配器。主线内核没有 CH341 的 I2C 适配器实现。

```
SHT45 ── I2C ── CH341A ── USB ── i2c-ch341 ── /dev/i2c-N ── sht45-hwmon ── hwmon
```

## 模块

| 模块 | 作用 |
| --- | --- |
| `i2c-ch341` | 把 CH341A 的 I2C 接口注册成标准 i2c 适配器，提供 `/dev/i2c-N` |
| `sht45-hwmon` | SHT45 驱动，暴露温度、湿度、采样间隔、精度档位与芯片序列号 |

## 编译与安装

需要目标内核的头文件。

```sh
make -C i2c-ch341
make -C sht45-hwmon
sudo make -C i2c-ch341 install
sudo make -C sht45-hwmon install
```

给还没启动的内核编译时传 `KVERSION`：

```sh
make -C i2c-ch341 KVERSION=6.12.121+deb13-amd64
```

## 使用

适配器模块加载后会出现在 `i2cdetect -l` 里，名字是 `i2c-ch341 at bus ...`。把传感器挂到总线上：

```sh
modprobe sht45-hwmon
echo sht45-hwmon 0x44 > /sys/bus/i2c/devices/i2c-<N>/new_device
cat /sys/bus/i2c/devices/<N>-0044/hwmon/hwmon*/temp1_input
```

摘除设备用适配器目录下的 `delete_device`：

```sh
echo 0x44 > /sys/bus/i2c/devices/i2c-<N>/delete_device
```

## 属性

| 属性 | 单位 | 说明 |
| --- | --- | --- |
| `temp1_input` | 毫摄氏度 | 只读 |
| `humidity1_input` | 毫百分比 | 只读 |
| `update_interval` | 毫秒 | 可读写，默认 1000，可设范围 20 以上 |
| `precision` | — | 可读写，`high` / `medium` / `low` |
| `serial_number` | — | 只读，8 位十六进制芯片序列号 |

`update_interval` 是缓存有效期：读取时若缓存未过期就直接返回上次的值，过期才发起一次测量。因此采样频率取决于读取频率与这个间隔中较小的那个。

`precision` 三档对应芯片的三种重复性设置，测量时长分别约 8.3 ms、4.5 ms、2.5 ms。间隔设到 20 ms 时，档位越低实际刷新越快。

精度切档与间隔调整都会立即生效，不需要重新加载模块。

## 参数

`i2c-ch341` 支持 `speed` 模块参数，取值 0/1/2/3 对应 20/100/400/750 kHz，默认 100 kHz。

```sh
modprobe i2c-ch341 speed=2
```

## 已知限制

- 适配器收不到 NAK：CH341 不把从机应答状态回传给主机，对不存在的地址读回的是全 `0xff` 而不是错误。设备是否真的在场只能靠协议层校验（SHT45 驱动用 CRC 判断）。
- 单条读消息最多 26 字节：CH341 的 bulk 端点只有 32 字节，读操作不跨包拆分，超长读取返回 `EOPNOTSUPP`。
- 写消息支持跨包拆分，但这条路径没有在真实器件上验证过。
- 只实现了 I2C 接口，CH341 的 GPIO 与中断接口未做。
- 适配器只报告 `I2C_FUNC_I2C`，不报告 SMBus 模拟能力，因此 `i2cdetect` 的 SMBus 探测不可用；判断器件是否在线请用 `i2ctransfer` 的真实事务。
- SHT45 的加热器命令尚未实现，命令表留在源码注释里。

## 许可

GPL-2.0-only，见 `LICENSE`。
