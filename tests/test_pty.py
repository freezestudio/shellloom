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
if failures:
    print("\n".join(failures))
    print(text[-2000:])
    sys.exit(1)
print("pty ok")
