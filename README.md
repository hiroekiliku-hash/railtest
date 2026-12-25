# railtest

在 Mac 终端模拟高铁分段售票和多人抢票。程序在本机生成模拟车次与乘客，退出后清空本次记录。

## 安装

支持 macOS 12 及以上版本，包含 Apple 芯片和 Intel 两种架构。安装 [Homebrew](https://brew.sh/) 后运行：

```sh
brew tap hiroekiliku-hash/tap
brew install hiroekiliku-hash/tap/railtest
railtest
```

## 试一次抢票

- 输入 `/full` 并回车，模拟 10000 名乘客抢购 576 张全程票。
- 按 `L` 切换互斥锁保护并重跑。关闭保护时，程序在座位副本上分别查询和写入，执行顺序由系统调度，重复票数可能随运行变化。
- 输入 `/conflict` 查看发生座位冲突的乘客，输入 `/all` 查看全部请求。再按 `L` 可恢复保护。
- 输入 `/mix` 模拟不同乘车区间，`/last` 模拟抢最后一张票，`/buy` 进入手动购票。按 `/` 查看命令，按 `q` 退出。

## 其他用法

```sh
railtest --demo                 # 购票、验票和列车位置示例
railtest --segments             # 核对随机区间的售票结果
railtest --bench > rounds.csv   # 逐轮结果写入文件，终端显示汇总
```

## 更新与卸载

```sh
brew upgrade hiroekiliku-hash/tap/railtest
brew uninstall railtest
```

## 从源码编译

```sh
clang++ -std=c++17 -O2 -pthread railtest.cpp -o railtest
./railtest
```
