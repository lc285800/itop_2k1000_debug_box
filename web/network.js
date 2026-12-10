'use strict';

const get = (id) => document.getElementById(id);
const states = { idle: '未开始', connecting: '连接中', connected: '已连接', listening: '等待连接', ready: 'UDP 已打开' };
const results = { running: '进行中', connected: '成功', refused: '连接被拒绝', timeout: '超时', failed: '失败', 'no-reply': '无应答' };
const modes = { 'tcp-client': 'TCP 客户端', 'tcp-server': 'TCP 服务端', udp: 'UDP' };
const addressModes = { manual: '手动测试', dhcp: 'DHCP 自动获取' };
const profileResults = {
  'no-lease': '未收到 DHCP 租约，已恢复原网络配置。请检查路由器是否开启 DHCP。',
  overlap: 'DHCP 分配的网段与 eth0 管理口重叠，已恢复原网络配置。',
  'restore-failed': '切换失败，且无法恢复原连接。请检查 eth1 的链路后重新应用配置。',
  failed: '地址配置未能应用，请检查 eth1 的连接状态。',
};
const encoder = new TextEncoder();
const limit = 128;
let snapshot;
let history = [];
let cursor = 0;
let pending = false;
let connected = false;
let addressEdited = false;
let addressModeEdited = false;

function notice(message, bad = false) {
  get('net-notice').textContent = message;
  get('net-notice').classList.toggle('bad', bad);
}

function renderStatus() {
  const connection = get('net-connection');
  connection.textContent = connected ? snapshot.demo ? '本机回环演示' : '板端已连接' : '连接中断';
  connection.className = `pill ${connected ? snapshot.demo ? 'demo' : 'good' : 'bad'}`;
  const link = snapshot?.link;
  const session = snapshot?.session;
  const profile = snapshot?.profile;
  const switching = profile?.result === 'switching';
  const busy = session?.mode !== 'idle';
  const badge = get('net-link');
  badge.textContent = !connected ? '未知' : !link.present ? '未识别' : !link.up ? '已停用' : link.carrier ? '网线已连接' : '未连接网线';
  badge.className = `pill ${connected && link.carrier ? 'good' : ''}`;
  get('net-metrics').textContent = link ? [
    link.address ? `${link.address}/${link.prefix}` : '无 IPv4 地址',
    ...(link.speed > 0 ? [`${link.speed} Mbps`] : []),
    `TX ${session.tx} 字节`, `RX ${session.rx} 字节`,
  ].join(' · ') : '';
  get('net-session-state').textContent = session ? [states[session.state], modes[session.mode],
    session.localPort && `本地端口 ${session.localPort}`, session.peer, session.notice].filter(Boolean).join(' · ') : '';
  get('net-check-result').textContent = snapshot ? [
    snapshot.ping.result !== 'idle' && `Ping ${results[snapshot.ping.result]}`,
    snapshot.probe !== 'idle' && `TCP ${results[snapshot.probe]}`,
  ].filter(Boolean).join(' · ') : '';
  const output = get('net-ping-output');
  output.textContent = snapshot?.ping.output ?? '';
  output.hidden = !output.textContent;

  const modeBadge = get('net-profile-state');
  modeBadge.textContent = !connected ? '状态未知' : addressModes[profile?.mode] || '未配置';
  modeBadge.className = `pill ${connected && addressModes[profile?.mode] ? 'good' : ''}`;
  const profileMessage = get('net-profile-result');
  const profileError = profileResults[profile?.result] || '';
  profileMessage.textContent = !connected ? '' : !profile?.available ? '当前环境无法管理板卡网络配置。' :
    switching ? profile.target === 'dhcp' ? '正在请求 DHCP 地址…' : '正在应用手动配置…' :
    profileError || (profile.result === 'applied' && link.address ? `已生效 · ${link.address}/${link.prefix}` : '');
  profileMessage.classList.toggle('bad', !!profileError);
  profileMessage.hidden = !profileMessage.textContent;

  get('net-manual').disabled = pending || switching;
  get('net-dhcp').disabled = pending || switching;
  get('net-apply').disabled = !connected || !profile?.available || pending || switching || busy || !link.present ||
    snapshot.ping.result === 'running' || snapshot.probe === 'running';
  get('net-start').disabled = !connected || pending || switching || busy || !link.address || !link.up;
  get('net-stop').disabled = !connected || pending || !busy;
  get('net-send').disabled = !connected || pending || !['connected', 'ready'].includes(session?.state) ||
    !!session.pending || !session.peer;
  get('net-ping').disabled = !connected || pending || switching || !link.address || !link.up || snapshot.ping.result === 'running';
  get('net-probe').disabled = !connected || pending || switching || !link.address || !link.up || snapshot.probe === 'running';
}

function updateAddressMode() {
  const dhcp = get('net-dhcp').checked;
  get('net-manual-fields').hidden = dhcp;
  for (const id of ['net-address', 'net-prefix']) {
    get(id).disabled = dhcp;
    get(id).required = !dhcp;
  }
  get('net-mode-help').textContent = dhcp ? '先接入路由器，获取失败时会恢复原配置。' : '填写与被测设备同网段的地址，适合直连测试。';
  get('net-apply').textContent = dhcp ? '启用 DHCP' : '应用手动配置';
}

function updateMode() {
  const mode = get('net-mode').value;
  for (const [id, hidden] of [['net-local', mode === 'tcp-client'], ['net-peer', mode === 'tcp-server'], ['net-peer-port', mode === 'tcp-server']]) {
    const input = get(id);
    input.disabled = hidden;
    input.required = !hidden && (id === 'net-local' || mode === 'tcp-client');
    input.closest('label').hidden = hidden;
  }
  get('net-peer').placeholder = mode === 'udp' ? '留空时回复最近发送方' : '192.168.3.100';
}

function renderLog() {
  const hex = get('net-display').value === 'hex';
  const table = get('net-log');
  const follow = table.scrollHeight - table.scrollTop - table.clientHeight < 24;
  const decoders = new Map();
  const rows = history.map((item) => {
    const date = new Date(item.ms);
    const time = `${date.toLocaleTimeString('zh-CN', { hour12: false })}.${String(date.getMilliseconds()).padStart(3, '0')}`;
    const bytes = item.hex.match(/../g) ?? [];
    const key = `${item.direction}-${item.peer}`;
    if (!decoders.has(key)) decoders.set(key, new TextDecoder());
    let content = hex ? bytes.join(' ') : decoders.get(key).decode(Uint8Array.from(bytes, (byte) => parseInt(byte, 16)), { stream: !item.datagram });
    if (bytes.length < item.size) content += ` …（显示前 ${bytes.length} 字节）`;
    const row = document.createElement('tr');
    [time, item.direction, item.peer, item.size, content].forEach((value, index) => {
      const cell = row.insertCell();
      cell.textContent = value;
      if (index === 1) cell.className = item.direction.toLowerCase();
    });
    return row;
  });
  get('net-events').replaceChildren(...rows);
  get('net-empty').hidden = rows.length > 0;
  if (follow) table.scrollTop = table.scrollHeight;
}

async function api(path, fields) {
  const options = fields ? { method: 'POST', headers: { 'X-Debug-Box': '1' }, body: fields.join(' ') } : {};
  const response = await fetch(`/api/net/${path}`, { cache: 'no-store', ...options });
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || `HTTP ${response.status}`);
  return result;
}

async function poll() {
  try {
    const data = await api(`status?since=${cursor}&limit=${limit}`);
    if (snapshot && snapshot.epoch !== data.epoch) {
      history = [];
      cursor = 0;
      renderLog();
    } else {
      cursor = data.latest;
      if (data.missed) notice('部分历史数据已超出板端缓冲区。', true);
      if (data.events.length) {
        history = history.concat(data.events).slice(-limit);
        renderLog();
      }
    }
    snapshot = data;
    connected = true;
    if (!addressModeEdited && addressModes[data.profile?.mode]) {
      get(data.profile.mode === 'dhcp' ? 'net-dhcp' : 'net-manual').checked = true;
      updateAddressMode();
    }
    if (!addressEdited && data.profile?.result !== 'switching') {
      const manualAddress = data.profile?.manualAddress || (data.profile?.mode === 'manual' ? data.link.address : '');
      get('net-address').value = manualAddress;
      if (manualAddress) get('net-prefix').value = data.profile?.manualPrefix || data.link.prefix;
    }
  } catch (error) {
    connected = false;
  } finally {
    renderStatus();
    setTimeout(poll, 350);
  }
}

async function action(path, fields, message) {
  if (!connected || pending) return;
  pending = true;
  renderStatus();
  try {
    await api(path, fields);
    notice(message);
  } catch (error) {
    notice(error.message, true);
  } finally {
    pending = false;
    renderStatus();
  }
}

for (const id of ['net-address', 'net-prefix']) get(id).addEventListener('input', () => { addressEdited = true; });
for (const id of ['net-manual', 'net-dhcp']) get(id).addEventListener('change', () => {
  addressModeEdited = true;
  updateAddressMode();
});
get('net-config').addEventListener('submit', (event) => {
  event.preventDefault();
  if (get('net-dhcp').checked) action('dhcp', ['eth1'], '已请求切换到 DHCP。');
  else action('configure', [get('net-address').value.trim(), get('net-prefix').value], '已提交手动配置。');
});
get('net-diagnostics').addEventListener('submit', (event) => {
  event.preventDefault();
  const target = get('net-check-host').value.trim();
  if (event.submitter?.value === 'probe') {
    if (!get('net-check-port').value) return notice('请填写要检查的 TCP 端口。', true);
    action('probe', [target, get('net-check-port').value], '已开始检测 TCP 端口。');
  } else {
    action('ping', [target], '已开始 Ping。');
  }
});
get('net-mode').addEventListener('change', updateMode);
get('net-session').addEventListener('submit', (event) => {
  event.preventDefault();
  const mode = get('net-mode').value;
  const peer = mode === 'tcp-server' ? '' : get('net-peer').value.trim();
  if (peer && !get('net-peer-port').value) return notice('请填写对端端口。', true);
  action('start', [mode, peer || '-', peer ? get('net-peer-port').value : '0', mode === 'tcp-client' ? '0' : get('net-local').value], '已启动测试会话。');
});
get('net-stop').addEventListener('click', () => action('stop', ['eth1'], '已关闭本次测试会话。'));
get('net-send-form').addEventListener('submit', (event) => {
  event.preventDefault();
  const input = get('net-input').value;
  const hex = get('net-format').value === 'hex' ? input.replace(/\s/g, '') :
    Array.from(encoder.encode(input), (byte) => byte.toString(16).padStart(2, '0')).join('');
  if (!/^(?:[\da-f]{2}){1,512}$/i.test(hex)) return notice('请输入 1～512 字节。HEX 每个字节使用两位数字。', true);
  action('send', [hex], `已提交 ${hex.length / 2} 字节。`);
});
get('net-display').addEventListener('change', renderLog);
get('net-clear').addEventListener('click', () => { history = []; renderLog(); });

updateMode();
updateAddressMode();
poll();
