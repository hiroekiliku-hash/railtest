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
    out = run(keys=keys + "q").split("\033[2J")[-1]
    out = re.sub(r"\033\[[\d;]*m", "", out)
    for item in expected:
        assert item in out, (item, out)


buy = "1\n1\n1\n2\n1\n"
two = buy + "1\n2\n3\n1\n"
board = "/board\n"
sample = "/sample\n"
screen("", "乘客购票", "乘客验票", "列车状态查询", "座位乘客查询", "并发抢票测试")
for i, title in enumerate(["乘客购票", "乘客验票", "列车状态查询", "座位乘客查询", "并发抢票测试"], 1):
    screen(str(i) + "\n", title)
screen(two, "乘客1", "乘客2", "1 号座   票号 2")
screen(two + "1\n1\n3\n", "无票")
screen(two + "/lookup\n", "当前无人", "尚未上车", "票号 2")
screen(two + board + "\n", "验票通过")
screen(two + board + "\n\n", "车票已使用")
screen(two + board + "\t\t2\n", "乘客与车票不符")
screen(two + board + "\t\t\t2\n", "上车站不符")
screen(two + board + "\t9\n", "车票不存在")
for stamp, result in [("0849","尚未到站"), ("08:50","验票通过"), ("0900","列车已发车"),
                      ("2459","时间应为"), ("1260","时间应为")]:
    screen(two + board + "\t"*4 + stamp + "\n", result)
screen(two + board + "\n" + board + "\n/state\n0922\n", "乘客2/1号座")
screen(sample, "合肥南 → 巢湖东", "乘客1/1号座", "在车 0/2")
screen(sample + "0922\n", "G01   巢湖东", "乘客2/1号座", "乘客3/1号座")
screen(sample + "1005\n", "已到终点", "在车 0/1", "在车 0/2")
for stamp, result in [("0855","当前无人"), ("0856","在座 乘客1"), ("0920","当前无人"),
                      ("0922","在座 乘客2"), ("0945","当前无人")]:
    screen(sample + "/lookup\n\t\t" + stamp + "\n", result)
screen(sample + "/lookup\n2\t2\n", "尚未售票")
screen(sample + "/lookup\n\t2\n", "座位号无效")
screen(buy + sample, "请先重置")
screen(sample + "/reset\n1\n/state\n", "在车 0/1", "在车 0/2")
screen(sample + "/full\nL", "已关闭", "模拟出票")
screen(sample + "/full\nLL", "成功 576 人", "重复售票 0 张")
screen(sample + "/mix\n/shared\n", "分段共用", "重复售票 0 张")
screen(sample + "/last\n/won\n", "成功 1 人", "576 号座")
screen(sample + "/full\nL/state\n0922\n", "乘客2/1号座", "乘客3/1号座")
assert "G02" in run("--demo")
assert "oversold=0" in run("--segments")
rows = list(csv.DictReader(run("--bench").splitlines()))
assert len(rows) == 20 and all(r["sold"] == "576" and r["oversold"] == "0" for r in rows)
print("OK: five menus, boarding, passenger timelines, seat reuse, lock switch and 20 benchmark rounds")
