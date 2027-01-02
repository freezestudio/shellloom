#!/usr/bin/env python3
"""真实 PTY 下的全屏 TUI 测试（仅在测试阶段使用 Python）。

覆盖：标题/状态栏、编辑与历史、斜杠命令、? 快捷键弹窗、Tab 命令补全、
@ 文件补全、bracketed paste 多行输入、主题切换、结构化提问卡片、
运行中排队插话（steer）以及 Ctrl-C 中断。
"""
import atexit, fcntl, os, pty, re, select, socket, struct, subprocess, sys, tempfile, termios, time, unicodedata

binary, server, root = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(root, exist_ok=True)

failures = []

class Screen:
    """极简终端屏幕模拟器：解析光标定位、清行/清屏与 UTF-8 宽字符。"""
    def __init__(self, w=80, h=24):
        self.w, self.h = w, h
        self.rows = [[' '] * w for _ in range(h)]
        self.r = self.c = 0

    def feed(self, data):
        text = data.decode('utf-8', 'ignore')
        i = 0
        while i < len(text):
            ch = text[i]
            if ch == '\x1b':
                if text[i:i+2] == '\x1b]':
                    # OSC 序列（背景色查询/应答）：跳到 BEL 或 ST
                    j = i + 2
                    while j < len(text):
                        if text[j] == '\x07':
                            j += 1
                            break
                        if text[j] == '\x1b' and j + 1 < len(text) and text[j+1] == '\\':
                            j += 2
                            break
                        j += 1
                    i = j
                    continue
                m = re.match(r'\x1b\[([0-9;?]*)([A-Za-z])', text[i:])
                if m:
                    params, cmd = m.group(1), m.group(2)
                    if cmd in 'Hf':
                        ps = [int(x) if x else 1 for x in params.split(';')] if params else [1, 1]
                        self.r = (ps[0] if len(ps) > 0 else 1) - 1
                        self.c = (ps[1] if len(ps) > 1 else 1) - 1
                    elif cmd == 'K':
                        if params in ('', '0'):
                            self.rows[self.r][self.c:] = [' '] * (self.w - self.c)
                        elif params == '2':
                            self.rows[self.r] = [' '] * self.w
                    elif cmd == 'J' and params == '2':
                        self.rows = [[' '] * self.w for _ in range(self.h)]
                    i += m.end()
                    continue
                i += 1
                continue
            if ch == '\r':
                self.c = 0
            elif ch == '\n':
                self.r = min(self.h - 1, self.r + 1)
            elif ch == '\b':
                self.c = max(0, self.c - 1)
            elif ord(ch) >= 32:
                w = 2 if unicodedata.east_asian_width(ch) in 'WF' else 1
                if 0 <= self.r < self.h and 0 <= self.c < self.w:
                    self.rows[self.r][self.c] = ch
                    if w == 2 and self.c + 1 < self.w:
                        self.rows[self.r][self.c + 1] = ''
                self.c = min(self.w - 1, self.c + w)
            i += 1

    def text(self):
        return '\n'.join(''.join(row).rstrip() for row in self.rows)

    def input_row(self):
        return ''.join(self.rows[-2]).rstrip()

    def footer(self):
        return ''.join(self.rows[-1]).rstrip()


class Session:
    def __init__(self, scenario, extra_env=None, files=None, home_files=None):
        self.root = tempfile.mkdtemp(prefix='tui-', dir=root)
        self.home = os.path.join(self.root, 'home')
        self.work = os.path.join(self.root, 'work')
        os.makedirs(os.path.join(self.home, 'commands'))
        os.makedirs(self.work)
        with open(os.path.join(self.home, 'commands', 'mytest.md'), 'w') as f:
            f.write('---\ndescription: completion test command\n---\nRun mytest $ARGUMENTS\n')
        for name, content in (home_files or {}).items():
            path = os.path.join(self.home, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w') as f:
                f.write(content)
        for name, content in (files or {}).items():
            path = os.path.join(self.work, name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w') as f:
                f.write(content)
        sock = socket.socket()
        sock.bind(('127.0.0.1', 0))
        self.port = str(sock.getsockname()[1])
        sock.close()
        self.log = os.path.join(self.root, 'req.log')
        self.srv = subprocess.Popen([server, self.port, scenario, self.log],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        atexit.register(lambda p=self.srv: p.kill() if p.poll() is None else None)
        time.sleep(0.25)
        env = dict(os.environ, SHELLLOOM_HOME=self.home, HOME=self.home,
                   OPENAI_API_KEY='dummy', SHELLLOOM_RETRY_BASE_MS='2',
                   SHELLLOOM_NO_CATALOG_SYNC='1')
        if extra_env:
            env.update(extra_env)
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 24, 80, 0, 0))
        self.proc = subprocess.Popen(
            [binary, '--model', 'fake-model', '--api-base', 'http://127.0.0.1:%s/v1' % self.port,
             '--api-key-env', 'OPENAI_API_KEY'],
            stdin=slave, stdout=slave, stderr=slave, cwd=self.work, env=env, close_fds=True)
        atexit.register(lambda p=self.proc: p.kill() if p.poll() is None else None)
        os.close(slave)
        self.raw = b''
        # 等待 TUI 首帧就绪（PTY 初始化较慢时避免在 raw 模式前写入丢键）
        end = time.time() + 5.0
        while time.time() < end:
            self.drain(0.05)
            if 'Ready' in self.screen().text():
                break

    def drain(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.master], [], [], 0.01)
            if not r:
                continue
            try:
                data = os.read(self.master, 65536)
            except OSError:
                break
            if not data:
                break
            self.raw += data
        return self.screen().text()

    def send(self, data, wait=0.25):
        if isinstance(data, str):
            data = data.encode()
        try:
            os.write(self.master, data)
        except OSError:
            pass
        return self.drain(wait)

    def screen(self):
        sc = Screen()
        sc.feed(self.raw)
        return sc

    def wait_for(self, needle, timeout=4.0):
        end = time.time() + timeout
        last = ''
        while time.time() < end:
            last = self.screen().text()
            if needle in last:
                return last
            self.drain(0.08)
            last = self.screen().text()
            if needle in last:
                return last
        failures.append('timed out waiting for %r; screen tail:\n%s' % (needle, last[-1500:]))
        return last

    def read_log(self):
        try:
            return open(self.log, encoding='utf-8', errors='replace').read()
        except OSError:
            return ''

    def wait_gone(self, needle, timeout=3.0):
        end = time.time() + timeout
        while time.time() < end:
            if needle not in self.screen().text():
                return True
            self.drain(0.03)
        return False

    def close(self, quit_input=True):
        if self.proc.poll() is None:
            if quit_input:
                end = time.time() + 2.0
                while time.time() < end and self.proc.poll() is None:
                    self.drain(0.03)
                    if 'Ready' in self.screen().footer():
                        break
                self.send('\x15/quit\r', 0.15)
                end = time.time() + 4.0
                while time.time() < end and self.proc.poll() is None:
                    self.drain(0.03)
            if self.proc.poll() is None:
                self.proc.kill()
            self.proc.wait(timeout=2)
        self.srv.kill()
        self.srv.wait(timeout=2)


def check(cond, msg):
    if not cond:
        failures.append(msg)

# ------------------------------------------------------------------ 基础 TUI / 编辑 / 命令 / 补全
s = Session('basic', files={'notes.txt': 'hello\n', 'subdir/app.py': 'print(1)\n'})
initial = s.drain(0.7)
check('shellloom 0.1.0' in initial, 'header/banner missing product/version')
check('openai-responses' in initial, 'header missing provider')
check('Ready' in initial, 'footer initial state missing')
check('Enter 发送' in initial or '> ' in initial, 'input prompt missing')

# 编辑 + 退格 + 发送
s.send('hello worldd\x7f\r', 0.15)
after = s.wait_for('All done. Created proof.txt.', 5.0)
check('> hello world' in after, 'backspace-edited user message not shown')
check('Responses reply.' in after or 'All done. Created proof.txt.' in after, 'assistant reply missing')
check('turn 2' in s.screen().footer(), 'footer turn count not updated')

# 历史：上箭头取回；Ctrl-C 清空输入
s.send('\x1b[A', 0.2)
check('hello world' in s.screen().input_row(), 'up-arrow did not recall history')
s.send('\x03', 0.05)
s.wait_for('^C', 2.0)
check('hello world' not in s.screen().input_row(), 'Ctrl-C did not clear input')

# /cost
s.send('/cost\r', 0.05)
s.wait_for('model calls: 2', 3.0)
after = s.screen().text()
check('model calls: 2' in after, '/cost output missing')

# ? 快捷键弹窗，任意键关闭
s.send('?', 0.05)
s.wait_for('快捷键（按任意键关闭）', 3.0)
after = s.screen().text()
check('快捷键' in after and 'Ctrl-O' in after, 'shortcuts modal missing')
s.send('x', 0.05)
check(s.wait_gone('快捷键（按任意键关闭）'), 'shortcuts modal did not close')

# Tab 补全 /he -> /help，并显示帮助
s.send('/he', 0.05)
s.wait_for('show commands and shortcuts', 3.0)
after = s.screen().text()
check('/help' in after and 'show commands and shortcuts' in after, 'command completion popup missing')
s.send('\t', 0.05)
end = time.time() + 2.0
while time.time() < end and '/help' not in s.screen().input_row():
    s.drain(0.02)
check('/help' in s.screen().input_row(), 'Tab did not accept /help completion')
s.send('\r', 0.05)
s.wait_for('Shortcuts', 3.0)
after = s.screen().text()
check('/quit' in after and 'Shortcuts' in after, '/help output not shown')

# 多候选 /m 列出 /model 与 /mytest，然后清空
s.send('\x15/m', 0.05)
s.wait_for('/mytest', 3.0)
after = s.screen().text()
check('/model' in after and '/mytest' in after, 'multiple command completions not listed')
s.send('\x15', 0.05)
end = time.time() + 2.0
while time.time() < end and s.screen().input_row().strip() != '>':
    s.drain(0.02)

# @ 文件补全
s.send('@not', 0.05)
s.wait_for('@notes.txt', 3.0)
after = s.screen().text()
check('@notes.txt' in after, '@ file completion missing')
s.send('\t', 0.05)
end = time.time() + 2.0
while time.time() < end and 'notes.txt' not in s.screen().input_row():
    s.drain(0.02)
check('notes.txt' in s.screen().input_row(), 'Tab did not accept @ file completion')
s.send('\x15', 0.05)
end = time.time() + 2.0
while time.time() < end and s.screen().input_row().strip() != '>':
    s.drain(0.02)

# bracketed paste 多行输入保持在同一个输入框，Enter 只发送一次
before_reqs = s.read_log().count('=====REQUEST')
s.send('\x1b[200~pasted line one\npasted line two\x1b[201~', 0.05)
s.wait_for('pasted line two', 3.0)
after = s.screen().text()
check('pasted line one' in after and 'pasted line two' in after, 'multiline paste not shown in input')
check('~' not in s.screen().input_row(), 'bracket paste terminator leaked into input')
s.send('\r', 0.05)
s.wait_for('turn 3', 4.0)
s.wait_for('Ready', 4.0)
after = s.screen().text()
check('pasted line one' in after and 'pasted line two' in after, 'pasted message not in conversation')
check(s.read_log().count('=====REQUEST') == before_reqs + 1, 'pasted message submitted more than once')

# 主题与 thinking 设置持久化
s.send('/theme\r', 0.05)
s.wait_for('主题', 3.0)
time.sleep(0.2)
s.send('\x1b[B', 0.05)
s.wait_for('▸ light', 3.0)
s.send('\r', 0.05)
s.wait_for('theme set to light', 3.0)
check('theme set to light' in s.screen().text(), 'theme picker did not switch to light')
s.send('/thinking off\r', 0.05)
s.wait_for('thinking display set to off', 3.0)
check('thinking display set to off' in s.screen().text(), '/thinking off output missing')
try:
    cfg = open(os.path.join(s.home, 'config.json')).read()
except OSError:
    cfg = ''
check('"theme": "light"' in cfg and '"show_thinking": "off"' in cfg, 'theme/thinking not persisted')
s.close()
check(s.proc.returncode == 0, 'basic TUI exit code %s' % s.proc.returncode)

# ------------------------------------------------------------------ 运行中插话（steer）
s = Session('slow_tool')
s.drain(0.6)
s.send('start task\r', 0.05)
s.wait_for('$ sleep 1.2', 3.0)
s.send('steer please\r', 0.05)
s.wait_for('[steer] queued', 3.0)
after = s.screen().text()
check('[steer] queued' in after, 'steer queued notice missing')
s.wait_for('Steered done.', 5.0)
logtext = s.read_log()
check(logtext.count('=====REQUEST') >= 2 and 'steer please' in logtext.split('=====REQUEST')[-1],
      'steer text not delivered to next model step')
s.close()
check(s.proc.returncode == 0, 'steer TUI exit code %s' % s.proc.returncode)

# ------------------------------------------------------------------ 结构化提问卡片
s = Session('ask_once')
s.drain(0.6)
s.send('hello\r', 0.05)
s.wait_for('Question 1/1: Pick one?', 4.0)
after = s.screen().text()
check('1) alpha' in after and '2) beta' in after, 'question card options missing')
s.send('2', 0.05)
s.wait_for('Question answered.', 4.0)
after = s.screen().text()
check('回答 Pick one?：beta' in after, 'question answer notice missing')
logtext = s.read_log()
check('beta' in logtext.split('=====REQUEST')[-1], 'question answer not sent to model')
s.close()
check(s.proc.returncode == 0, 'question TUI exit code %s' % s.proc.returncode)

# ------------------------------------------------------------------ Ctrl-C 中断运行中的回合
s = Session('long_command')
s.drain(0.6)
s.send('hello\r', 0.05)
s.wait_for('$ sleep 30', 4.0)
s.send('\x03', 0.05)
s.wait_for('[interrupted]', 4.0)
after = s.screen().text()
check('[interrupted]' in after, 'interrupt notice missing')
check('Ready' in s.screen().footer(), 'footer not idle after interrupt')
s.close()
check(s.proc.returncode == 0, 'interrupt TUI exit code %s' % s.proc.returncode)

# ------------------------------------------------------------------ Markdown 表格 / 代码高亮
s = Session('markdown_final')
s.drain(0.6)
s.send('hi\r', 0.05)
out = s.wait_for('Name', 4.0)
check('Heading' in out, 'markdown heading missing')
check('bold and code and link (https://example.com)' in out, 'markdown inline formatting missing')
check('int main() { return 0; } // ok' in out, 'code block content missing')
check('├' in out and '┼' in out and '│ one' in out, 'markdown table missing borders/body')
check('Name' in out and 'Value' in out, 'markdown table header missing')
s.close()

# ------------------------------------------------------------------ 运行中 bash 实时输出
s = Session('slow_output')
s.drain(0.6)
s.send('hi\r', 0.05)
mid = s.wait_for('live-1', 4.0)
check('live-1' in mid or 'live-' in mid, 'live tool output not shown while running')
out = s.wait_for('Output done.', 5.0)
check('[exit 0' in out, 'tool result after live output missing')
s.close()

# ------------------------------------------------------------------ Follow-up 队列 / Alt+Up 取回
s = Session('slow_tool')
s.drain(0.6)
s.send('start task\r', 0.05)
s.wait_for('$ sleep 1.2', 3.0)
s.send('steer restore\r', 0.05)
s.wait_for('[steer] queued', 3.0)
s.send('\x1b[1;3A', 0.05)   # Alt+Up 取回排队消息到输入框
out = s.wait_for('已将排队消息取回输入框', 3.0)
check('steer restore' in s.screen().input_row(), 'Alt+Up did not restore queued steer to editor')
s.send('\x15', 0.05)
s.send('after followup\x1b\r', 0.05)   # Alt+Enter 排队 follow-up
s.wait_for('[follow-up] queued', 3.0)
s.wait_for('Steered done.', 5.0)
time.sleep(0.3)
s.drain(0.5)
logtext = s.read_log()
check('after followup' in logtext.split('=====REQUEST')[-1], 'follow-up message not sent as next turn')
check(s.read_log().count('=====REQUEST') >= 3, 'follow-up did not start a new model call')
s.close()

# ------------------------------------------------------------------ 设置菜单 / 快捷键绑定 / 模糊选择 / 搜索面板 / 引号 @ 补全
s = Session('final_only', files={'my file.txt': 'hi\n'},
            home_files={'keybindings.json': '{"app.model.select":"ctrl+l","app.session.resume":"ctrl+r"}'})
s.drain(0.6)
s.send('\x0c', 0.05)  # Ctrl-L（被重绑定为 model.select）
out = s.wait_for('选择模型', 3.0)
check('gpt-6.1-sol' in out, 'custom keybinding did not open model picker')
s.send('opus', 0.05)  # 输入筛选
out = s.wait_for('claude-opus-5-5', 3.0)
check('claude-opus-5-5' in out, 'fuzzy picker filter did not find claude-opus-5-5')
s.send('\x1b', 0.05)
time.sleep(0.2)
s.drain(0.2)

# /settings 菜单：切换主题
s.send('/settings\r', 0.05)
s.wait_for('设置  ', 3.0)
s.send('\r', 0.05)
s.wait_for('主题: light', 3.0)
out = s.screen().text()
check('主题: light' in out, '/settings did not cycle theme to light')
s.send('\x1b', 0.05)
time.sleep(0.2)
s.drain(0.2)
try:
    cfg = open(os.path.join(s.home, 'config.json')).read()
except OSError:
    cfg = ''
check('"theme": "light"' in cfg, '/settings did not persist theme')

# 引号 @ 文件补全
s.send('@"my', 0.05)
out = s.wait_for('@my file.txt', 3.0)
check('@my file.txt' in out, 'quoted @ completion did not list file with space')
s.send('\t', 0.05)
end = time.time() + 2.0
while time.time() < end and '"my file.txt"' not in s.screen().input_row():
    s.drain(0.02)
check('@"my file.txt"' in s.screen().input_row(), 'quoted @ completion did not insert quoted path')
s.send('\x15', 0.05)
time.sleep(0.2)
s.drain(0.2)

# 先发一条消息，再测试 Ctrl-F 搜索面板
s.send('hello searchable world\r', 0.05)
s.wait_for('Responses reply.', 4.0)
s.wait_for('Ready', 3.0)
s.send('\x06', 0.05)  # Ctrl-F
s.wait_for('查找：输入要搜索的文本', 3.0)
s.send('searchable', 0.05)
out = s.wait_for('查找 [1/1]', 3.0)
check('searchable' in out and 'Enter' in out, 'find panel counts/preview missing')
s.send('\x1b', 0.05)
s.wait_for('Ready', 3.0)
s.close()

# ------------------------------------------------------------------ /fork /new /tree /resume 会话切换
s = Session('final_only')
s.drain(0.6)
s.send('hi\r', 0.05)
s.wait_for('Responses reply.', 4.0)
s.wait_for('Ready', 3.0)
head = s.screen().text()
m_sid = re.search(r'(\d{8}-\d{6}-[0-9a-f]{6})', head)
first_sid = m_sid.group(1) if m_sid else ''
s.send('/fork\r', 0.05)
s.wait_for('已分叉到新会话', 4.0)
s.send('/new Demo Title\r', 0.05)
s.wait_for('已新建会话', 4.0)
s.wait_for('fake-model', 3.0)
check('fake-model' in s.screen().footer(), '/new did not inherit current connection model')
s.send('/tree\r', 0.05)
out = s.wait_for('会话树', 4.0)
check(out.count('2027') >= 3 or 'Demo Title' in out, '/tree did not list sessions')
s.send('\x1b', 0.05)
time.sleep(0.2)
s.drain(0.2)
s.send('/resume\r', 0.05)
s.wait_for('恢复会话', 4.0)
time.sleep(0.2)
prefix = first_sid[:15]
if prefix:
    s.send(prefix, 0.05)   # 通过模糊筛选定位原会话（不是当前新会话）
    s.wait_for('[' + prefix + ']', 4.0)
    s.send('\r', 0.05)
    s.wait_for('已恢复会话', 4.0)
else:
    s.send('2', 0.05)
    s.wait_for('已恢复会话', 4.0)
s.close()

if failures:
    print('\n'.join(failures))
    sys.exit(1)
print('pty ok')
