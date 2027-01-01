#!/usr/bin/env python3
"""真实 PTY 下的行编辑与中断测试（仅在测试阶段使用 Python）。"""
import os, pty, select, subprocess, sys, tempfile, time

binary, server, root = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(os.path.join(root, "home"))
os.makedirs(os.path.join(root, "home", "commands"))
os.makedirs(os.path.join(root, "work"))
with open(os.path.join(root, "home", "commands", "mytest.md"), "w") as f:
    f.write("---\ndescription: completion test command\n---\nRun mytest $ARGUMENTS\n")
port = "18999"
srv = subprocess.Popen([server, port, "final_only"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.3)
env = dict(os.environ, SHELLLOOM_HOME=os.path.join(root, "home"), HOME=os.path.join(root, "home"),
           OPENAI_API_KEY="dummy", SHELLLOOM_RETRY_BASE_MS="2")
master, slave = pty.openpty()
proc = subprocess.Popen(
    [binary, "--model", "fake-model", "--api-base", "http://127.0.0.1:%s/v1" % port, "--api-key-env", "OPENAI_API_KEY"],
    stdin=slave, stdout=slave, stderr=slave, cwd=os.path.join(root, "work"), env=env, close_fds=True)
os.close(slave)
captured = b""

def drain(seconds):
    global captured
    end = time.time() + seconds
    while time.time() < end:
        ready, _, _ = select.select([master], [], [], 0.05)
        if ready:
            try:
                data = os.read(master, 4096)
            except OSError:
                break
            if not data:
                break
            captured += data

def send(data):
    try:
        os.write(master, data)
    except OSError:
        pass

try:
    drain(0.8)
    send(b"hello worldd\x7fd\r")   # 退格修正为 hello world
    drain(1.2)
    send(b"\x1b[A")             # 上箭头取回历史
    drain(0.2)
    send(b"\x03")               # Ctrl-C 清空
    drain(0.2)
    send(b"/co")
    drain(0.1)
    send(b"\x15/cost\r")        # Ctrl-U 清空后输入 /cost
    drain(0.3)
    send(b"\x15/he\t")          # Tab 补全 /he -> /help
    drain(0.2)
    send(b"\r")
    drain(0.3)
    send(b"\x15/m\t")           # 多候选：/model 与用户命令 /mytest
    drain(0.3)
    send(b"\x15\x1b[200~pasted line one\npasted line two\x1b[201~")  # bracketed paste 多行转单行
    drain(0.2)
    send(b"\r")
    drain(0.5)
    send(b"\x15/quit\r")
    drain(0.5)
    proc.wait(timeout=3)
finally:
    if proc.poll() is None:
        proc.kill()
    srv.kill()
text = captured.decode("utf-8", "replace")
failures = []
if proc.returncode != 0:
    failures.append("exit code %s" % proc.returncode)
if "hello world" not in text:
    failures.append("backspace-edited line not visible")
if "Responses reply." not in text:
    failures.append("streamed/final reply missing")
marker = "hello worldd^C"
if marker not in text:
    failures.append("Ctrl-C did not print on the recalled history line")
else:
    tail = text.split(marker, 1)[1]
    if "hello worldd" in tail:
        failures.append("Ctrl-C did not clear the recalled history line")
if "model calls: 1" not in text:
    failures.append("/cost output missing")
if "Commands:" not in text:
    failures.append("Tab completion did not complete /help")
if "/mytest" not in text:
    failures.append("Tab completion did not list user command")
if "Unknown command" in text:
    failures.append("completion inserted an invalid command")
if "pasted line one pasted line two" not in text:
    failures.append("bracketed paste did not keep multiline text on one line")
if text.count("Responses reply.") != 2:
    failures.append("bracketed paste submitted more than one message")

# 运行中插话（steer）：bash 工具执行期间输入下一行，模型下一步应看到它
root2 = os.path.join(root, "steer")
os.makedirs(os.path.join(root2, "home"))
os.makedirs(os.path.join(root2, "work"))
port2 = "19001"
log2 = os.path.join(root2, "req.log")
srv2 = subprocess.Popen([server, port2, "slow_tool", log2], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.3)
env2 = dict(os.environ, SHELLLOOM_HOME=os.path.join(root2, "home"), HOME=os.path.join(root2, "home"),
            OPENAI_API_KEY="dummy", SHELLLOOM_RETRY_BASE_MS="2", SHELLLOOM_NO_CATALOG_SYNC="1")
master2, slave2 = pty.openpty()
proc2 = subprocess.Popen(
    [binary, "--model", "fake-model", "--api-base", "http://127.0.0.1:%s/v1" % port2, "--api-key-env", "OPENAI_API_KEY"],
    stdin=slave2, stdout=slave2, stderr=slave2, cwd=os.path.join(root2, "work"), env=env2, close_fds=True)
os.close(slave2)
captured2 = ""

def drain2(seconds):
    global captured2
    end = time.time() + seconds
    while time.time() < end:
        ready, _, _ = select.select([master2], [], [], 0.05)
        if ready:
            try:
                data = os.read(master2, 4096)
            except OSError:
                break
            if not data:
                break
            captured2 += data.decode("utf-8", "replace")
            if not isinstance(captured2, str):
                captured2 = str(captured2)

def send2(data):
    try:
        os.write(master2, data)
    except OSError:
        pass

try:
    drain2(0.8)
    send2(b"start task\r")
    drain2(0.4)
    send2(b"steer please\r")
    drain2(2.2)
    send2(b"/quit\r")
    drain2(0.5)
    proc2.wait(timeout=3)
finally:
    if proc2.poll() is None:
        proc2.kill()
    srv2.kill()
if proc2.returncode != 0:
    failures.append("steer exit code %s" % proc2.returncode)
if "Steered done." not in captured2:
    failures.append("steer final reply missing")
if "[steer] queued" not in captured2:
    failures.append("steer queued notice missing")
try:
    logtext = open(log2, encoding="utf-8", errors="replace").read()
except OSError:
    logtext = ""
if logtext.count("=====REQUEST") < 2 or "steer please" not in logtext.split("=====REQUEST")[-1]:
    failures.append("steer text not delivered to next model step")
if failures:
    print("\n".join(failures))
    print(text[-2000:])
    print(captured2[-2000:])
    sys.exit(1)
print("pty ok")
