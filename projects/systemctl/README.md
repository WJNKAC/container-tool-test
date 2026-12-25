# systemctl-lite（labs/src/systemctl）

面向 System A 容器的轻量 `systemctl` 客户端。真 systemctl 有 "Running in
chroot" 守卫（PID 1 必须 systemd），在本 chroot 里不可用；本客户端直接连
system 总线上的 `org.freedesktop.systemd1`（由 `systema-sysw.systemd` 桥
声明），没有 PID 1 检查，ruri chroot 内可正常工作。

依赖只有 `dbus-1`（libdbus，dbus 包自带），无 libsystemd。

## 支持的命令

```
list-units [pattern...]          list-unit-files [pattern...]
start|stop|restart|try-restart UNIT...
reload|reload-or-restart UNIT...
daemon-reload
is-active|is-failed UNIT...      is-enabled UNIT...
status|show UNIT...
```

enable/disable/link 未实现（桥未暴露 EnableUnitFiles/DisableUnitFiles）。

## 编译（arm64 chroot 内）

```sh
apt install gcc libdbus-1-dev
make
sudo make install    # 装到 /usr/local/bin/systemctl（PATH 优先于 /usr/bin 的真 systemctl）
```

交叉编译（host）：

```sh
make CC=aarch64-linux-gnu-gcc \
     PKGCFG=aarch64-linux-gnu-pkg-config
```

## 运行前提

1. systema-sysi 已启动（workers 含 sysw）；
2. system bus 已运行：`dbus-broker-launch --system` 或 `dbus-daemon --system --nofork &`
   （容器内 dbus-daemon 可能因 cap drop 报 `Failed to drop capabilities`，
   用 dbus-broker 即可）；
3. `busctl list` 里 `org.freedesktop.systemd1` 应显示 `systema-sysw.systemd`
   的 PID 属主，而非 `(activatable)`。若显示 activatable，说明 systemd 包的
   激活文件 `org.freedesktop.systemd1.service` 会被触发去 exec 真 systemd——
   应将其改名屏蔽。

## 验证

```sh
systemctl list-units
systemctl status -.slice
systemctl start foo.service
systemctl daemon-reload
```
