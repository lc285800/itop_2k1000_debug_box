'use strict';

const get = (id) => document.getElementById(id);
const monitor = { rows: [], cursor: 0, epoch: null, paused: false, version: 0 };
const channelNames = ['can0', 'can1'];
const maxRows = 10000;
const viewport = get('can-scroll');
const rowHeight = 40;
let filtered = [];
let offsets = {};
let totals = {};
const localTime = new Intl.DateTimeFormat('zh-CN', {
  hour: '2-digit', minute: '2-digit', second: '2-digit', hour12: false,
});
let latestLink = [];
let pending = false;

const taskStates = { running: '发送中', complete: '已完成', stopped: '已停止', failed: '已中止' };
const busStates = {
  'error-active': ['ERROR-ACTIVE', 'good'],
  'error-warning': ['错误警告', 'warn'],
  'error-passive': ['错误被动', 'warn'],
  'bus-off': ['Bus-Off', 'bad'],
  stopped: ['已停用', ''],
  sleeping: ['休眠', ''],
  missing: ['未识别', ''],
  simulated: ['模拟通道', 'demo'],
  unknown: ['状态不可用', ''],
};

function status(text, kind = '') {
  get('notice').textContent = text;
  get('notice').className = `notice ${kind}`;
}

function renderChannels(links) {
  latestLink = links;
  const cards = links.map((link) => {
    const card = document.createElement('article');
    card.className = 'channel';
    card.innerHTML = '<div class="channel-head"><strong></strong><span class="pill"></span></div>' +
      '<div class="metrics"><span>波特率 <b></b></span><span>RX <b></b></span><span>TX <b></b></span></div>' +
      '<p class="period-status" hidden></p>';
    card.querySelector('strong').textContent = link.name;
    const badge = card.querySelector('.pill');
    badge.textContent = !link.present ? '未识别' : link.up ? '已启用' : '已停用';
    if (link.up) badge.classList.add('good');
    const [rate, rx, tx] = card.querySelectorAll('b');
    rate.textContent = link.bitrate ? `${link.bitrate / 1000} kbit/s` : '—';
    rx.textContent = link.rx;
    tx.textContent = link.tx;
    const task = link.periodic;
    if (task && task.state !== 'idle') {
      const summary = card.querySelector('.period-status');
      const count = task.count ? `${task.sent}/${task.count}` : task.sent;
      summary.hidden = false;
      summary.classList.toggle('active', task.state === 'running');
      summary.classList.toggle('failed', task.state === 'failed');
      summary.textContent = `周期${taskStates[task.state]} · ${task.id}${task.remote ? ' RTR' : ''} · ${task.interval} ms · ${count} 帧`;
      if (task.error) summary.textContent += ` · ${task.error}`;
    }
    return card;
  });
  get('channels').replaceChildren(...cards);
  renderDiagnostics();
  updateButtons();
}

function renderDiagnostics() {
  const filter = get('filter').value;
  const visible = latestLink.filter((link) => filter === 'all' || link.name === filter);
  get('bus-diagnostics').replaceChildren(...visible.map((link) => {
    const info = link.diagnostic || {};
    const [label, level] = busStates[info.state] || busStates.unknown;
    const channel = document.createElement('div');
    channel.className = 'diagnostic-channel';
    channel.innerHTML = '<strong></strong><span class="pill"></span><span class="diagnostic-counts"></span>';
    channel.querySelector('strong').textContent = link.name;
    const badge = channel.querySelector('.pill');
    badge.className = `pill ${level}`;
    badge.textContent = label;
    const counts = [
      `TEC ${info.txErrors ?? '—'}`, `REC ${info.rxErrors ?? '—'}`,
      `总线错误 ${info.busErrors ?? '—'}`, `Bus-Off ${info.busOffs ?? '—'}`,
    ];
    if (link.up && info.errorFrames === false && info.state !== 'simulated') counts.push('错误帧订阅不可用');
    channel.querySelector('.diagnostic-counts').textContent = counts.join(' · ');
    return channel;
  }));
}

function updateButtons() {
  document.querySelectorAll('form button').forEach((button) => { button.disabled = pending; });
  const task = latestLink.find((link) => link.name === get('tx-channel').value)?.periodic;
  const running = task?.state === 'running';
  get('stop-periodic').disabled = pending || !running;
  get('send-submit').disabled = pending || (running && get('send-mode').value === 'periodic');
}

function updateSendForm() {
  const remote = get('frame-type').value === 'r';
  const periodic = get('send-mode').value === 'periodic';
  get('data-field').hidden = remote;
  get('payload').disabled = remote;
  get('dlc-field').hidden = !remote;
  get('request-dlc').disabled = !remote;
  get('request-dlc').required = remote;
  get('period-fields').hidden = !periodic;
  for (const id of ['period-ms', 'period-count']) {
    get(id).disabled = !periodic;
    get(id).required = periodic;
  }
  get('send-submit').textContent = periodic ? '启动周期发送' : '发送一帧';
  updateButtons();
}

function visibleRows(rows = monitor.rows) {
  const filter = get('filter').value;
  const diagnosticsOnly = get('diagnostics-only').getAttribute('aria-pressed') === 'true';
  return rows.filter((frame) => (filter === 'all' || frame.channel === filter) && (!diagnosticsOnly || frame.error));
}

function describeError({ classes, controller, protocol, location }) {
  // SocketCAN error classes and payload flags from linux/can/error.h.
  const labels = [];
  if (classes & 0x40) labels.push('Bus-Off');
  if (classes & 0x100) labels.push('控制器已重启');
  if (classes & 0x20) labels.push('未收到 ACK');
  else if ((classes & 0x08) && location === 0x19) labels.push('ACK 槽错误');
  if (classes & 0x01) labels.push('发送超时');
  if (classes & 0x10) labels.push('收发器异常');
  if (classes & 0x04) {
    if (controller & 0x03) labels.push('控制器缓冲溢出');
    if (controller & 0x0c) labels.push('错误警告');
    if (controller & 0x30) labels.push('错误被动');
    if (controller & 0x40) labels.push('恢复 ERROR-ACTIVE');
    if (!controller) labels.push('控制器错误');
  }
  if (classes & 0x08) {
    if (protocol & 0x19) labels.push('位错误');
    if (protocol & 0x02) labels.push('格式错误');
    if (protocol & 0x04) labels.push('填充错误');
    if (protocol & 0x20) labels.push('总线过载');
  }
  return labels.join(' · ') || ((classes & 0x08) ? '协议错误' : '总线错误');
}

function rowValues(frame) {
  const date = new Date(frame.ms);
  const time = `${localTime.format(date)}.${String(date.getMilliseconds()).padStart(3, '0')}`;
  if (frame.error) return [time, frame.channel, 'ERR', '', '', '总线诊断', '', describeError(frame.error)];
  return [time, frame.channel, frame.direction, frame.id, frame.extended ? '扩展' : '标准',
    frame.remote ? '远程请求（RTR）' : '数据帧', frame.dlc, frame.data.match(/../g)?.join(' ') ?? ''];
}

function renderRows(added = []) {
  const top = viewport.scrollTop;
  filtered = visibleRows();
  const filter = get('filter').value;
  const counts = channelNames.filter(name => filter === 'all' || filter === name)
    .map(name => `${name}  TX ${totals[name + 'TX'] || 0} · RX ${totals[name + 'RX'] || 0}`);
  get('can-counts').textContent = counts.join('　|　') +
    `　　筛选 ${filtered.length} 条 · 缓存 ${monitor.rows.length} / ${maxRows}`;
  get('empty').hidden = filtered.length > 0;
  const target = top && added.length ? top + visibleRows(added).length * rowHeight : 0;
  drawWindow(target);
  viewport.scrollTop = target;
}

function spacer(count) {
  const row = document.createElement('tr');
  row.setAttribute('aria-hidden', 'true');
  const cell = row.insertCell();
  cell.colSpan = 9;
  cell.className = 'spacer';
  cell.style.height = `${count * rowHeight}px`;
  return row;
}

function drawWindow(top = viewport.scrollTop) {
  const end = Math.max(0, filtered.length - Math.max(0, Math.floor(top / rowHeight) - 8));
  const start = Math.max(0, end - Math.ceil(viewport.clientHeight / rowHeight) - 18);
  const rows = filtered.slice(start, end).reverse().map((frame) => {
    const row = document.createElement('tr');
    const task = frame.periodic;
    const [time, ...values] = rowValues(frame);
    const sequence = frame.sequence ?? '—';
    if (frame.error) row.classList.add('diagnostic-row');
    [time, sequence, ...values].forEach((value, index) => {
      const cell = row.insertCell();
      cell.textContent = value;
      if (index === 1 && !frame.error) {
        cell.className = 'period-index';
        if (task) cell.title = `周期发送 ${task.index}/${task.total || '持续'}`;
      }
      if (index === 3) cell.className = frame.direction.toLowerCase();
    });
    return row;
  });
  if (end < filtered.length) rows.unshift(spacer(filtered.length - end));
  if (start) rows.push(spacer(start));
  get('frames').replaceChildren(...rows);
}

let scheduled = false;
function scheduleDraw() {
  if (scheduled) return;
  scheduled = true;
  requestAnimationFrame(() => {
    scheduled = false;
    drawWindow();
  });
}
viewport.addEventListener('scroll', scheduleDraw);
window.addEventListener('resize', scheduleDraw);

async function api(path, options) {
  const response = await fetch(`/api/can/${path}`, { cache: 'no-store', ...options });
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || `HTTP ${response.status}`);
  return result;
}

async function poll() {
  let delay = 300;
  const version = monitor.version;
  try {
    const list = monitor.paused ? '' : '&batch=512';
    const data = await api(`status?since=${monitor.cursor}${list}`);
    const badge = get('connection');
    badge.textContent = data.demo ? '演示模式' : '板端已连接';
    badge.className = `pill ${data.demo ? 'demo' : 'good'}`;
    renderChannels(data.links);
    if (version !== monitor.version) return;
    if (monitor.epoch !== null && monitor.epoch !== data.epoch) {
      monitor.epoch = data.epoch;
      monitor.rows = [];
      monitor.cursor = 0;
      offsets = {};
      totals = {};
      renderRows();
      return;
    }
    monitor.epoch = data.epoch;
    if (monitor.paused) return;
    monitor.cursor = data.next;
    if (data.next < data.latest) delay = 0;
    if (data.missed) status('部分历史报文已超出板端缓冲区。', 'bad');
    if (data.frames.length) {
      for (const frame of data.frames) {
        if (frame.error) continue;
        const key = frame.channel + frame.direction;
        frame.sequence -= offsets[key] || 0;
        totals[key] = frame.sequence;
      }
      monitor.rows = monitor.rows.concat(data.frames).slice(-maxRows);
      renderRows(data.frames);
    }
  } catch (error) {
    get('connection').textContent = '连接中断';
    get('connection').className = 'pill bad';
  } finally {
    setTimeout(poll, delay);
  }
}

async function action(path, fields, success) {
  if (pending) return;
  pending = true;
  updateButtons();
  try {
    await api(path, { method: 'POST', headers: { 'X-Debug-Box': '1' }, body: fields.join(' ') });
    status(success);
  } catch (error) {
    status(error.message, 'bad');
  } finally {
    pending = false;
    updateButtons();
  }
}

get('configure').addEventListener('submit', (event) => {
  event.preventDefault();
  const channel = get('config-channel').value;
  action('up', [channel, get('bitrate').value], `${channel} 已启用。`);
});

get('stop').addEventListener('click', () => {
  const channel = get('config-channel').value;
  action('down', [channel], `${channel} 已停用。`);
});

get('config-channel').addEventListener('change', () => {
  const link = latestLink.find((item) => item.name === get('config-channel').value);
  if ([...get('bitrate').options].some((option) => Number(option.value) === link?.bitrate)) {
    get('bitrate').value = link.bitrate;
  }
});

get('frame-type').addEventListener('change', updateSendForm);
get('send-mode').addEventListener('change', updateSendForm);
get('tx-channel').addEventListener('change', updateButtons);
get('stop-periodic').addEventListener('click', () => {
  const channel = get('tx-channel').value;
  action('periodic-stop', [channel], `${channel} 周期发送已停止。`);
});

get('send').addEventListener('submit', (event) => {
  event.preventDefault();
  const channel = get('tx-channel').value;
  const format = get('format').value;
  const type = get('frame-type').value;
  const periodic = get('send-mode').value === 'periodic';
  const id = get('identifier').value.trim().replace(/^0x/i, '');
  const data = get('payload').value.replace(/\s/g, '');
  const idLimit = format === 's' ? 0x7ff : 0x1fffffff;
  if (!/^[\da-f]{1,8}$/i.test(id) || parseInt(id, 16) > idLimit) {
    status(`CAN ID 必须在 0～${idLimit.toString(16).toUpperCase()} 之间。`, 'bad');
  } else if (type === 'd' && !/^(?:[\da-f]{2}){0,8}$/i.test(data)) {
    status('数据需要为 0～8 字节，每字节填写两位十六进制数。', 'bad');
  } else {
    const payload = type === 'r' ? get('request-dlc').value : data || '-';
    const fields = [channel, format, id, type, payload];
    if (periodic) {
      fields.push(get('period-ms').value, get('period-count').value);
      action('periodic-start', fields, `${channel} 周期任务已启动。`);
    } else {
      action('send', fields, `${channel} 已提交一帧。`);
    }
  }
});

get('filter').addEventListener('change', () => {
  renderDiagnostics();
  renderRows();
});
get('diagnostics-only').addEventListener('click', (event) => {
  const button = event.currentTarget;
  const pressed = button.getAttribute('aria-pressed') === 'true';
  button.setAttribute('aria-pressed', String(!pressed));
  renderRows();
});
get('pause').addEventListener('click', () => {
  monitor.paused = !monitor.paused;
  monitor.version += 1;
  get('pause').textContent = monitor.paused ? '继续' : '暂停';
  get('pause').setAttribute('aria-pressed', String(monitor.paused));
});

get('clear').addEventListener('click', async () => {
  const version = ++monitor.version;
  try {
    const data = await api('status?since=0');
    if (version === monitor.version) {
      monitor.epoch = data.epoch;
      monitor.cursor = data.latest;
      totals = {};
      for (const link of data.links) {
        offsets[link.name + 'TX'] = link.tx;
        offsets[link.name + 'RX'] = link.rx;
      }
      monitor.rows = [];
      monitor.version += 1;
      renderRows();
    }
  } catch (error) {
    status('暂时无法读取板端日志位置。', 'bad');
  }
});

get('export').addEventListener('click', () => {
  const frames = visibleRows();
  if (!frames.length) return status('当前通道没有可导出的报文。', 'bad');
  const csvRows = [['时间', '序号', '通道', '方向', 'CAN ID', '格式', '类型', 'DLC', '数据（HEX）', '周期序号', '周期总数']];
  frames.forEach((frame) => {
    const [time, ...values] = rowValues(frame);
    csvRows.push([time, frame.sequence ?? '', ...values, frame.periodic?.index ?? '', frame.periodic?.total || '']);
  });
  const csv = '\ufeff' + csvRows.map((row) => row.join(',')).join('\r\n') + '\r\n';
  const url = URL.createObjectURL(new Blob([csv], { type: 'text/csv;charset=utf-8' }));
  const link = document.createElement('a');
  link.href = url;
  link.download = 'can-frames.csv';
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
});

renderChannels(channelNames.map((name) => ({ name, rx: 0, tx: 0 })));
updateSendForm();
renderRows();
poll();
