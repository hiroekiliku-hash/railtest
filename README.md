# railtest

在 Mac 终端模拟两趟高铁的购票、验票和乘车过程。记录仅在本次运行中保留。使用模拟身份信息，无需填写真实证件号。

## 安装或更新

```sh
brew tap hiroekiliku-hash/tap
brew install hiroekiliku-hash/tap/railtest
railtest
```

已安装时运行 `brew update`，再运行 `brew upgrade hiroekiliku-hash/tap/railtest`。用 `railtest --version` 核对版本。支持 macOS 12 及以上，包含 Apple 芯片和 Intel 两种架构。

## 查看两趟列车

启动后输入 `/sample` 并回车，载入三名乘客的购票和验票记录。默认显示 09:10 的位置和乘客，输入 `0922` 再按回车查看下一时刻。输入 `/lookup` 查看 G01 的 1 号座。选中时间，分别输入 0910、0920 和 0922，可看到乘客 1 在座、座位暂空、乘客 2 在座。已有购票记录时示例不会覆盖数据。

| 主菜单 | 命令 | 用法 |
|---|---|---|
| 1 乘客购票 | `/buy` | 选车次、起点和终点，确认后自动分配座位。每次购票对应一位模拟乘客。 |
| 2 乘客验票 | `/board` | 默认选中当前车次首张未验车票，也可修改车次、票号、乘客编号、车站和时间。到站起允许验票，发车时停止。 |
| 3 列车状态查询 | `/state` | 输入当日时间，查看 G01、G02 的位置和已上车且未到目的地的乘客。 |
| 4 座位乘客查询 | `/lookup` | 输入车次编号 1 或 2、座位号、时间，查看在座乘客和各段售票情况。 |
| 5 并发抢票测试 | `/test` | 使用独立测试列车，不会改动前四项的记录。 |

上下键或 Tab 选择字段，左右键调整，输入数字可直接替换。时间支持 0922 和 09:22。回车提交，Esc 返回，q 退出。用 `/reset` 确认清空手动购票及验票记录。模拟按输入的时刻查询，允许回看历史时刻。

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

运行交互测试：

```sh
python3 test_terminal.py ./railtest
```
