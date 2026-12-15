'use strict';

const get = (id) => document.getElementById(id);
const configuration = ['serial-baud', 'serial-bits', 'serial-parity', 'serial-stop-bits'];
const drafts = new Map();
const decoders = new Map();
const encoder = new TextEncoder();
const endings = { '': '', lf: '0A', cr: '0D', crlf: '0D0A' };
let selected;
let snapshot;
let history = [];
let cursor = 0;
let paused = false;
let pending = false;
let connected = false;
let rxConfigKey;
const rowLimit = 250;

function showNotice(message, bad = false) {
  get('serial-notice').textContent = message;
  get('serial-notice').classList.toggle('bad', bad);
}

function activePort() {
  return snapshot?.ports.find((port) => port.name === selected);
}

function renderStatus() {
  get('serial-clear').disabled = !connected || pending;
  const port = activePort();
  const opened = port?.opened ?? false;
  const task = port?.periodic;
  const connection = get('serial-connection');
  connection.textContent = connected ? snapshot.demo ? '演示模式' : '板端已连接' : '连接中断';
  connection.className = `pill ${connected ? snapshot.demo ? 'demo' : 'good' : 'bad'}`;
  get('serial-device').textContent = port?.device || (selected === '485' ? '/dev/ttyS4' : '/dev/ttyS3');
  const state = get('serial-state');
  state.textContent = connected ? opened ? '已打开' : '已关闭' : '状态未知';
  state.className = `pill ${connected && opened ? 'good' : ''}`;
  get('serial-metrics').textContent = port ? [
    `${port.baud} bit/s`, port.format, `TX ${port.tx} 字节`, `RX ${port.rx} 字节`,
    ...(port.rxMode ? [port.rxMode === 'raw' ? '按驱动读取' : `接收空闲 ${port.rxIdleMs} ms`] : []),
    ...(task?.interval ? [`周期${task.active ? '发送中' : task.count && task.sent === task.count ? '已完成' : '已停止'} ${task.sent}${task.count ? `/${task.count}` : ''} 次`] : []),
    ...(port.pending ? [`待写入 ${port.pending} 字节`] : []),
    ...(port.error ? [port.error] : []),
  ].join(' · ') : '';
  configuration.forEach((id) => { get(id).disabled = opened || pending; });
  get('serial-open').disabled = !connected || opened || pending;
  get('serial-close').disabled = !connected || !opened || pending;
  get('serial-send').disabled = !connected || !opened || pending || !!port?.pending || !!task?.active;
  get('serial-stop-periodic').disabled = !connected || pending || !task?.active;
  const key = `${selected}:${port?.rxMode}:${port?.rxIdleMs}`;
  if (port?.rxMode && key !== rxConfigKey) {
    get('serial-rx-mode').value = port.rxMode;
    if (port.rxIdleMs) get('serial-rx-idle').value = port.rxIdleMs;
    rxConfigKey = key;
  }
  get('serial-rx-apply').disabled = !connected || pending || !port?.rxMode;
  get('serial-rx-mode').disabled = get('serial-rx-apply').disabled;
  updateRxFields();
}

function updateRxFields() {
  const manual = get('serial-rx-mode').value === 'manual';
  get('serial-rx-idle-field').hidden = !manual;
  get('serial-rx-idle').disabled = !manual || get('serial-rx-mode').disabled;
  get('serial-rx-idle').required = manual;
}

function saveDraft() {
  drafts.set(selected, configuration.map((id) => get(id).value));
}

function showDraft(port) {
  const defaults = selected === '485' ? '9600' : '115200';
  const values = drafts.get(selected) ?? (port ? [String(port.baud), ...port.format] : [defaults, '8', 'N', '1']);
  configuration.forEach((id, index) => { get(id).value = values[index]; });
}

function switchPort() {
  selected = location.hash === '#485' ? '485' : '232';
  ['232', '485'].forEach((name) => {
    const nav = get(`nav-${name}`);
    if (name === selected) nav.setAttribute('aria-current', 'page');
    else nav.removeAttribute('aria-current');
  });
  get('serial-title').textContent = `RS-${selected} 串口调试`;
  showDraft(activePort());
  if (snapshot) renderStatus();
  renderRows();
}

function visibleRows() {
  return history.filter((event) => event.port === selected);
}

function renderRows() {
  const hexView = get('serial-display').value === 'hex';
  const streamView = get('serial-view').value === 'stream';
  const output = get(streamView ? 'serial-stream' : 'serial-log');
  const follow = output.hidden || output.scrollHeight - output.scrollTop - output.clientHeight < 24;
  const events = visibleRows();
  get('serial-log').hidden = streamView;
  get('serial-stream').hidden = !streamView;
  if (streamView) {
    const received = events.filter((event) => event.direction === 'RX');
    output.textContent = received.map((event) => hexView ? hexBytes(event) : event.text).join(hexView ? ' ' : '');
    get('serial-empty').hidden = received.length > 0;
    if (follow) output.scrollTop = output.scrollHeight;
    return;
  }
  const rows = events.map((event) => {
    const date = new Date(event.ms);
    const time = `${date.toLocaleTimeString('zh-CN', { hour12: false })}.${String(date.getMilliseconds()).padStart(3, '0')}`;
    const row = document.createElement('tr');
    const sequence = event.sequence ? event.total ? `${event.sequence}/${event.total}` : event.sequence : '—';
    [time, sequence, event.direction, event.hex.length / 2, hexView ? hexBytes(event) : escapeControls(event.text)].forEach((value, index) => {
      const cell = row.insertCell();
      cell.textContent = value;
      if (index === 1 && event.sequence) cell.className = 'period-index';
      if (index === 2) cell.className = event.direction.toLowerCase();
    });
    return row;
  });
  get('serial-events').replaceChildren(...rows);
  get('serial-empty').hidden = rows.length > 0;
  if (follow) output.scrollTop = output.scrollHeight;
}

function hexBytes(event) {
  return event.hex.match(/../g).join(' ');
}

function escapeControls(text) {
  return text.replace(/[\r\n\t\0]/g, (character) => ({ '\r': '\\r', '\n': '\\n', '\t': '\\t', '\0': '\\0' })[character]);
}

function decode(event) {
  const key = `${event.port}-${event.direction}`;
  if (!decoders.has(key)) decoders.set(key, new TextDecoder());
  const bytes = Uint8Array.from(event.hex.match(/../g), (byte) => parseInt(byte, 16));
  const text = decoders.get(key).decode(bytes, { stream: true });
  return { ...event, text };
}

async function api(path, fields) {
  const options = fields ? { method: 'POST', headers: { 'X-Debug-Box': '1' }, body: fields.join(' ') } : {};
  const response = await fetch(`/api/serial/${path}`, { cache: 'no-store', ...options });
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || `HTTP ${response.status}`);
  return result;
}

async function poll() {
  try {
    const status = await api(`status?since=${cursor}&limit=${rowLimit}`);
    const first = !snapshot;
    if (snapshot && status.epoch !== snapshot.epoch) {
      cursor = 0;
      history = [];
      decoders.clear();
      renderRows();
    } else {
      for (const port of status.ports) {
        const previous = snapshot?.ports.find(item => item.name === port.name);
        if (!previous || previous.logStart === port.logStart) continue;
        history = history.filter(event => event.port !== port.name);
        decoders.delete(port.name + '-RX');
        decoders.delete(port.name + '-TX');
        if (selected === port.name) renderRows();
      }
      if (status.missed) {
        decoders.clear();
        showNotice('部分历史数据已超出板端缓冲区。', true);
      }
      cursor = status.latest;
      if (status.events.length) {
        history = history.concat(status.events.map(decode)).slice(-rowLimit);
        if (!paused) renderRows();
      }
    }
    snapshot = status;
    connected = true;
    if (first && !drafts.has(selected)) showDraft(activePort());
    renderStatus();
  } catch (error) {
    connected = false;
    renderStatus();
  } finally {
    setTimeout(poll, 150);
  }
}

async function action(path, fields, message) {
  if (pending || !connected) return;
  pending = true;
  renderStatus();
  try {
    await api(path, [selected, ...fields]);
    showNotice(message);
  } catch (error) {
    showNotice(error.message, true);
  } finally {
    pending = false;
    renderStatus();
  }
}

configuration.forEach((id) => get(id).addEventListener('change', saveDraft));
get('serial-configure').addEventListener('submit', (event) => {
  event.preventDefault();
  const [baud, ...format] = configuration.map((id) => get(id).value);
  action('open', [baud, format.join('')], `RS-${selected} 已打开。`);
});
get('serial-close').addEventListener('click', () => action('close', [], `RS-${selected} 已关闭。`));
get('serial-rx-mode').addEventListener('change', updateRxFields);
get('serial-rx-settings').addEventListener('submit', (event) => {
  event.preventDefault();
  const mode = get('serial-rx-mode').value;
  const idle = mode === 'manual' ? get('serial-rx-idle').value : mode === 'raw' ? 'raw' : '0';
  action('rx-idle', [idle], `RS-${selected} 接收分组设置已应用。`);
});
get('serial-mode').addEventListener('change', () => {
  const periodic = get('serial-mode').value === 'periodic';
  get('serial-period-fields').hidden = !periodic;
  ['serial-period', 'serial-count'].forEach((id) => {
    get(id).disabled = !periodic;
    get(id).required = periodic;
  });
  get('serial-send').textContent = periodic ? '启动周期发送' : '发送';
});
get('serial-stop-periodic').addEventListener('click', () => action('periodic-stop', [], `RS-${selected} 周期发送已停止。`));
get('serial-send-form').addEventListener('submit', (event) => {
  event.preventDefault();
  const value = get('serial-input').value;
  const typed = get('serial-input-format').value === 'hex' ? value.replace(/\s/g, '') :
    Array.from(encoder.encode(value), (byte) => byte.toString(16).padStart(2, '0')).join('');
  if (!/^(?:[\da-f]{2})*$/i.test(typed)) return showNotice('HEX 输入需要每字节两位十六进制数。', true);
  const hex = typed + endings[get('serial-ending').value];
  if (!hex.length || hex.length > 1024) return showNotice('每次发送 1～512 字节，包含行尾。', true);
  if (get('serial-mode').value === 'periodic') {
    action('periodic-start', [hex, get('serial-period').value, get('serial-count').value], `RS-${selected} 周期发送已启动。`);
  } else {
    action('send', [hex], `RS-${selected} 已提交 ${hex.length / 2} 字节。`);
  }
});

get('serial-display').addEventListener('change', renderRows);
get('serial-view').addEventListener('change', renderRows);
get('serial-clear').addEventListener('click', () =>
  action('clear', [], '已清空 RS-' + selected + ' 收发日志和计数。'));
get('serial-pause').addEventListener('click', () => {
  paused = !paused;
  get('serial-pause').textContent = paused ? '继续' : '暂停';
  get('serial-pause').setAttribute('aria-pressed', String(paused));
  if (!paused) renderRows();
});
get('serial-export').addEventListener('click', () => {
  const rows = visibleRows();
  if (!rows.length) return showNotice('当前串口没有可导出的数据。', true);
  const lines = rows.map((event) => [new Date(event.ms).toISOString(), `RS-${event.port}`, event.direction, event.hex.length / 2, hexBytes(event), event.sequence ?? '', event.total || ''].join(','));
  const csv = '\ufeff时间（UTC）,串口,方向,字节数,数据（HEX）,周期序号,周期总数\r\n' + lines.join('\r\n');
  const url = URL.createObjectURL(new Blob([csv], { type: 'text/csv;charset=utf-8' }));
  const link = document.createElement('a');
  link.href = url;
  link.download = `rs-${selected}.csv`;
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
});

window.addEventListener('hashchange', switchPort);
switchPort();
poll();
