# 仓库
https://github.com/kinvcode/warstar_relay.git

# warstar_relay

Warstar 跨公网异地多机组队任务协同轻量中继服务端（纯 `Qt6::Core` + `Qt6::Network`，无 GUI 依赖，兼容 Ubuntu 22.04+ / 24.04+ 与 Windows）。

## Ubuntu 22.04+ 编译与部署

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build qt6-base-dev

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DWARSTAR_RELAY_BUILD_TESTS=OFF
cmake --build build -j
sudo cmake --install build
```

## 启动参数

```bash
warstar_relay --bind 0.0.0.0 --port 19780 --token d106052e8e0146c5295863d7ef6605e6ec38da5df82ae669 --idle-timeout 25
```

也可通过 `deploy/warstar-relay.service` 注册为 `systemd` 守护服务开机自启。


## 进程状态

查看当前是否在监听
```
sudo ss -tlnp | grep 19780
```

关闭进程
```
pkill -TERM warstar_relay
```