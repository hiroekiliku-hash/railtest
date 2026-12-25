"""End-to-end checks for the terminal simulator. Run with python3 test_terminal.py ./railtest."""
import csv
import re
import subprocess
import sys

exe = sys.argv[1] if len(sys.argv) > 1 else "railtest"


def run(*args, keys=""):
    return subprocess.run([exe, *args], input=keys, check=True, capture_output=True,
                          text=True, timeout=30).stdout


def screen(keys, *expected):
    out = run(keys=keys).split("\033[2J")[-1]
    out = re.sub(r"\033\[[\d;]*m", "", out)
    for item in expected:
        assert item in out, (item, out)


esc = "\033"
down, up, right, left = [esc + "[" + k for k in "BACD"]
buy = "\n" * 5
two = buy + "\n" + down + "\n\n\n"
board = "/board\n"
sample = "/sample\n"
screen("", "乘客购票", "乘客验票", "列车状态查询", "座位乘客查询", "并发抢票测试")
for i, title in enumerate(["乘客购票", "乘客验票", "列车状态查询", "座位乘客查询", "并发抢票测试"], 1):
    screen(down*(i-1) + "\n", title if i > 1 else "购票 / 车次")
screen(two, "乘客1", "乘客2", "1 号座   票号 2")
screen(two + "\n\n" + down + "\n", "无票")
screen(two + "/lookup\n", "当前无人", "尚未上车", "票号 2")
screen(two + board + "\n", "验票通过")
screen(two + board + "\n\n", "车票已使用")
screen(two + board + down*2 + "2\n", "乘客与车票不符")
screen(two + board + down*3 + "2\n", "上车站不符")
screen(two + board + down + "9\n", "车票不存在")
for stamp, result in [("0849","尚未到站"), ("08:50","验票通过"), ("0900","列车已发车"),
                      ("2459","时间应为"), ("1260","时间应为")]:
    screen(two + board + down*4 + stamp + "\n", result)
screen(two + board + "\n" + board + "\n/state\n0922\n", "乘客2/1号座")
screen(sample, "合肥南 → 巢湖东", "乘客1/1号座", "在车 0/2")
screen(sample + "0922\n", "G01   巢湖东", "乘客2/1号座", "乘客3/1号座")
screen(sample + "1005\n", "已到终点", "在车 0/1", "在车 0/2")
for stamp, result in [("0855","当前无人"), ("0856","在座 乘客1"), ("0920","当前无人"),
                      ("0922","在座 乘客2"), ("0945","当前无人")]:
    screen(sample + "/lookup\n" + down*2 + stamp + "\n", result)
screen(sample + "/lookup\n2" + down + "2\n", "尚未售票")
screen(sample + "/lookup\n" + down + "2\n", "座位号无效")
screen(buy + sample, "请先用 /reset")
screen(sample + "/reset\n\n/state\n", "在车 0/1", "在车 0/2")
screen(sample + "/full\nL", "已关闭", "模拟出票")
screen(sample + "/full\nLL", "成功 576 人", "重复售票 0 张")
screen(sample + "/mix\n/shared\n", "分段共用", "重复售票 0 张")
screen(sample + "/last\n/won\n", "成功 1 人", "576 号座")
screen(sample + "/full\nL/state\n0922\n", "乘客2/1号座", "乘客3/1号座")
# Navigation: no implicit exits, cross-tab jumps, numeric hotkeys or stale commands.
screen(esc*6 + right + left + "/board\n", "乘客验票", "请先购票")
screen("/quit\n", "无匹配功能")
screen("/quit\n" + esc + "/state\n", "列车状态查询")
screen("/buy\nq" + esc, "主页", "Q 退出")
screen("/buy\n" + right + left, "购票 / 车次")
screen("/test\n" + left, "并发抢票测试")
screen("0" + esc + "1" + down + "\n", "乘客验票")
assert run(keys="Q/board\n").count("\033[2J") == 1
screen("/", "功能索引", "乘车服务", "信息查询", "并发实验", "演示数据")
screen("/buy\n\n\n\n" + esc, "购票 / 到达站")
screen("/buy\n\n\n\n" + esc*2, "购票 / 出发站")
screen("/buy\n\n\n\n" + esc*3, "购票 / 车次")
screen("/buy\n\n\n\n" + esc*4, "主页")
screen("/set\n100\n4\n", "100 人", "4 个线程")
screen("/state\n09/bu" + esc + "22\n", "09:22")
screen("/full\n" + right, "第 2 /")
screen("/full\n" + right + left, "第 1 /")
screen("/full\n/seat 1\n", "座位 1", "共 1 条")
screen("/full\n/user 1\n", "用户 1", "共 1 条")
screen("/full\n/won\n\n" + esc, "/ 已出票", "共 576 条")
screen("/full\n/won\n\n" + esc*2, "/ 全部订单")
screen("/full\n/won\n\n" + esc*3, "并发抢票测试")
screen("/full\n/won\n\n" + esc*4, "主页")
screen("/full\n/lock\n", "无匹配功能")
screen("/full\n/", "本轮订单", "冲突用户", "按用户查找")
screen("/buy\n" + right + left + "\n", "购票 / 出发站")
screen("/state\n" + right, "时间   09:10")
screen("/board\n" + down*2 + "3" + esc + "/board\n", "乘客编号   1")
# Rehearse two trains and three passengers in one session.
first = two + "\n\n" + down + "\n" + board + down*2 + "2\n1\n\n" + board + "\n"
third = first + "/buy\n" + down + "\n\n" + down + "\n\n" + board + "\n"
screen(third, "乘客3 已上车")
screen(third + "/state\n0922\n", "乘客2/1号座", "乘客3/1号座")
screen(third + "/lookup\n1" + down*2 + "0920\n", "当前无人", "尚未上车")
assert "1.3.0" in run("--version")
assert "G02" in run("--demo")
assert "oversold=0" in run("--segments")
rows = list(csv.DictReader(run("--bench").splitlines()))
assert len(rows) == 20 and all(r["sold"] == "576" and r["oversold"] == "0" for r in rows)
print("OK: five menus, boarding, passenger timelines, seat reuse, lock switch and 20 benchmark rounds")

# All four trains are always present in the same session.
screen("/buy\n", "G01", "G02", "G03", "G04", "杭州西", "福州", "9 站   576 座", "12 站   1152 座")
def book(n, first, last):
    return "/buy\n" + down*(n-1) + "\n" + down*(first-1) + "\n" + down*(last-first-1) + "\n\n"

four = buy + book(2,1,3) + book(3,1,9) + book(4,1,12)
screen(four,"乘客1   G01","乘客2   G02","乘客3   G03","乘客4   G04","购票成功   1 号座")
screen(four + board + "\n","G04","乘客4 已上车")
screen(four + book(4,11,12),"南平市 -> 福州","购票成功   2 号座")
screen(four + book(3,8,9),"湖州 -> 杭州西","购票成功   2 号座")
screen(book(4,11,12) + board + "\n","南平市","验票通过")
screen(book(3,8,9) + board + down*3 + "2\n","上车站不符")
screen(book(4,11,12) + board + down*4 + "1223\n","列车已发车")
screen(sample + "/state\n0910\n","G01","G02","G03","G04","在车 1/576","在车 2/1152")
for when, expected in [("0914","乘客4"), ("0915",""), ("0916","乘客5"), ("1008",""), ("1009","乘客6")]:
    screen(sample + "/lookup\n3" + down*2 + when + "\n",
           "在座 " + expected if expected else "当前无人","合肥南 -> 宣城","宣城 -> 安吉","安吉 -> 杭州西")
screen(sample + "/lookup\n4" + down + "1152\n","尚未售票")
screen(sample + "/lookup\n4" + down + "1153\n","座位号无效")
screen(sample + "/lookup\n5\n","车次编号应为")
screen("/full 5\n","车次编号应为")
for n,seats in enumerate([1,2,576,1152],1):
    screen(f"/full {n}\n", f"G0{n}", f"成功 {seats} 人", "重复售票 0 张")
    screen(f"/last G0{n}\n/won\n", "成功 1 人", f"{seats} 号座", "重复售票 0 张")
for n in [3,4]:
    screen(f"/mix {n}\n/shared\n", f"G0{n}", "分段共用", "重复售票 0 张")
    screen(f"/mix {n}\nL", f"G0{n}", "已关闭")
    screen(f"/full {n}\nLL", f"G0{n}", "已开启", "重复售票 0 张")
screen(four + "/full 4\n/lookup\n", "G04", "乘客4", "合肥南 -> 福州")
print("OK: G01-G04 services, last segments, multi-user handovers and train-specific races")
