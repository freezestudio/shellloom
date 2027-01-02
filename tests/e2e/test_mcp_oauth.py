#!/usr/bin/env python3
"""MCP OAuth 端到端测试：元数据发现、动态客户端注册、PKCE 授权码回调、令牌刷新与登出。"""
import json, os, re, select, socket, stat, subprocess, sys, tempfile, time, urllib.request

binary, server, root = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(root, exist_ok=True)
home = os.path.join(root, 'home')
work = os.path.join(root, 'work')
os.makedirs(home); os.makedirs(work)
sock = socket.socket(); sock.bind(('127.0.0.1', 0)); port = str(sock.getsockname()[1]); sock.close()
log = os.path.join(root, 'req.log')
srv = subprocess.Popen([server, port, 'final_only', log],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.25)
env = dict(os.environ, SHELLLOOM_HOME=home, HOME=home, SHELLLOOM_NO_CATALOG_SYNC='1',
           SHELLLOOM_MCP_AUTOLOGIN='0', OPENAI_API_KEY='dummy')
with open(os.path.join(home, 'config.json'), 'w') as f:
    json.dump({'mcp_servers': {'docs': {'url': 'http://127.0.0.1:%s/mcp_oauth' % port}}}, f)

failures = []
def check(cond, msg):
    if not cond:
        failures.append(msg)

p = subprocess.Popen([binary, 'mcp', 'login', 'docs', '--no-browser'],
                     stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
err = b''
url = None
end = time.time() + 6
while time.time() < end:
    r, _, _ = select.select([p.stderr], [], [], 0.05)
    if r:
        chunk = os.read(p.stderr.fileno(), 4096)
        if not chunk:
            break
        err += chunk
        m = re.search(rb'http://\S+', err)
        if m:
            url = m.group(0).decode()
            break
check(url is not None, 'mcp login did not print an authorization URL')
if url:
    try:
        urllib.request.urlopen(url, timeout=5).read()
    except Exception as exc:
        check(False, 'authorization callback failed: %s' % exc)
try:
    out = p.stdout.read()
    rest = p.stderr.read()
    rc = p.wait(timeout=5)
except Exception:
    p.kill(); out = b''; rest = b''; rc = -1
check(rc == 0, 'mcp login exit code %s (stderr: %s)' % (rc, (err + rest).decode('utf-8', 'replace')[-300:]))
check(b'Signed in to docs' in out, 'mcp login success message missing')
store_path = os.path.join(home, 'mcp-oauth.json')
check(os.path.exists(store_path), 'mcp-oauth.json was not written')
if os.path.exists(store_path):
    check(stat.S_IMODE(os.stat(store_path).st_mode) == 0o600, 'mcp-oauth.json is not mode 0600')
    store = json.load(open(store_path))
    entry = store.get('servers', {}).get('docs', {})
    check(entry.get('access_token') == 'mcp-access-1', 'stored access token mismatch')
    check(entry.get('refresh_token') == 'mcp-refresh-1', 'stored refresh token mismatch')
    check(entry.get('client_id') == 'mcp-client-1', 'registered client_id not stored')

r = subprocess.run([binary, 'mcp', 'tools', 'docs'], env=env, capture_output=True, text=True, timeout=15)
check(r.returncode == 0 and 'http_tool' in r.stdout, 'mcp tools with oauth token failed: %s' % r.stderr[-200:])
r = subprocess.run([binary, 'mcp', 'call', 'docs', 'http_tool', '{}'], env=env, capture_output=True, text=True, timeout=15)
check(r.returncode == 0 and r.stdout.strip() == 'http-ok', 'mcp call with oauth token failed: %s' % r.stderr[-200:])
log_text = open(log, encoding='utf-8', errors='replace').read() if os.path.exists(log) else ''
check('Authorization: Bearer mcp-access-1' in log_text, 'access token was not sent to MCP server')

# 过期后自动刷新
if os.path.exists(store_path):
    store = json.load(open(store_path))
    store['servers']['docs']['expires_at'] = 1
    json.dump(store, open(store_path, 'w'))
r = subprocess.run([binary, 'mcp', 'call', 'docs', 'http_tool', '{}'], env=env, capture_output=True, text=True, timeout=15)
check(r.returncode == 0 and r.stdout.strip() == 'http-ok', 'mcp call after expiry failed: %s' % r.stderr[-200:])
log_text = open(log, encoding='utf-8', errors='replace').read() if os.path.exists(log) else ''
check('grant_type=refresh_token' in log_text, 'refresh token grant was not used')
check('Authorization: Bearer mcp-access-2' in log_text, 'refreshed access token was not sent')
if os.path.exists(store_path):
    store = json.load(open(store_path))
    check(store['servers']['docs'].get('access_token') == 'mcp-access-2', 'refreshed token not saved')

r = subprocess.run([binary, 'mcp', 'logout', 'docs'], env=env, capture_output=True, text=True, timeout=10)
check(r.returncode == 0 and 'Forgot OAuth sign-in' in r.stdout, 'mcp logout output missing')
if os.path.exists(store_path):
    store = json.load(open(store_path))
    check('docs' not in store.get('servers', {}), 'mcp logout did not remove stored token')
r = subprocess.run([binary, 'mcp', 'tools', 'docs'], env=env, capture_output=True, text=True, timeout=15)
check(r.returncode != 0 and 'login' in (r.stderr + r.stdout), 'mcp tools after logout should ask to login')

srv.kill(); srv.wait(timeout=2)
if failures:
    print('\n'.join(failures)); sys.exit(1)
print('mcp oauth ok')
