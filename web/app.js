'use strict';

const get = (id) => document.getElementById(id);
const monitor = { rows: [], cursor: 0, epoch: null, paused: false, version: 0 };
const channelNames = ['can0', 'can1'];
const maxRows = 300;
const localTime = new Intl.DateTimeFormat('zh-CN', {
  hour: '2-digit', minute: '2-digit', second: '2-digit', hour12: false,
});
let latestLink = [];
let pending = false;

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
      '<div class="metrics"><span>波特率 <b></b></span><span>RX <b></b></span><span>TX <b></b></span></div>';
    card.querySelector('strong').textContent = link.name;
    const badge = card.querySelector('.pill');
    badge.textContent = !link.present ? '未识别' : link.up ? '已启用' : '已停用';
    if (link.up) badge.classList.add('good');
    const [rate, rx, tx] = card.querySelectorAll('b');
    rate.textContent = link.bitrate ? `${link.bitrate / 1000} kbit/s` : '—';
    rx.textContent = link.rx;
    tx.textContent = link.tx;
    return card;
  });
  get('channels').replaceChildren(...cards);
}

function visibleRows() {
  const filter = get('filter').value;
  return monitor.rows.filter((frame) => filter === 'all' || frame.channel === filter);
}

function rowValues(frame) {
  const date = new Date(frame.ms);
  const time = `${localTime.format(date)}.${String(date.getMilliseconds()).padStart(3, '0')}`;
  return [time, frame.channel, frame.direction, frame.id, frame.extended ? '扩展' : '标准',
    frame.dlc, frame.remote ? 'RTR' : frame.data.match(/../g)?.join(' ') ?? ''];
}

function renderRows() {
  const frames = visibleRows();
  const rows = frames.slice().reverse().map((frame) => {
    const row = document.createElement('tr');
    rowValues(frame).forEach((value, index) => {
      const cell = row.insertCell();
      cell.textContent = value;
      if (index === 2) cell.className = frame.direction.toLowerCase();
    });
    return row;
  });
  get('frames').replaceChildren(...rows);
  get('empty').hidden = rows.length > 0;
}

async function api(path, options) {
  const response = await fetch(`/api/can/${path}`, { cache: 'no-store', ...options });
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || `HTTP ${response.status}`);
  return result;
}

async function poll() {
  const version = monitor.version;
  try {
    const list = monitor.paused ? '' : `&limit=${maxRows}`;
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
      renderRows();
      return;
    }
    monitor.epoch = data.epoch;
    if (monitor.paused) return;
    monitor.cursor = data.latest;
    if (data.missed) status('部分历史报文已超出板端缓冲区。', 'bad');
    if (data.frames.length) {
      monitor.rows = monitor.rows.concat(data.frames).slice(-maxRows);
      renderRows();
    }
  } catch (error) {
    get('connection').textContent = '连接中断';
    get('connection').className = 'pill bad';
  } finally {
    setTimeout(poll, 300);
  }
}

async function action(path, fields, success) {
  if (pending) return;
  pending = true;
  const buttons = document.querySelectorAll('form button');
  buttons.forEach((button) => { button.disabled = true; });
  try {
    await api(path, { method: 'POST', headers: { 'X-Debug-Box': '1' }, body: fields.join(' ') });
    status(success);
  } catch (error) {
    status(error.message, 'bad');
  } finally {
    pending = false;
    buttons.forEach((button) => { button.disabled = false; });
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

get('send').addEventListener('submit', (event) => {
  event.preventDefault();
  const channel = get('tx-channel').value;
  const format = get('format').value;
  const id = get('identifier').value.trim().replace(/^0x/i, '');
  const data = get('payload').value.replace(/\s/g, '');
  const idLimit = format === 's' ? 0x7ff : 0x1fffffff;
  if (!/^[\da-f]{1,8}$/i.test(id) || parseInt(id, 16) > idLimit) {
    status(`CAN ID 必须在 0～${idLimit.toString(16).toUpperCase()} 之间。`, 'bad');
  } else if (!/^(?:[\da-f]{2}){0,8}$/i.test(data)) {
    status('数据需要为 0～8 字节，每字节填写两位十六进制数。', 'bad');
  } else {
    action('send', [channel, format, id, data || '-'], `${channel} 已提交一帧。`);
  }
});

get('filter').addEventListener('change', renderRows);
get('pause').addEventListener('click', () => {
  monitor.paused = !monitor.paused;
  monitor.version += 1;
  get('pause').textContent = monitor.paused ? '继续' : '暂停';
  get('pause').setAttribute('aria-pressed', String(monitor.paused));
});

get('clear').addEventListener('click', async () => {
  const version = ++monitor.version;
  monitor.rows = [];
  renderRows();
  try {
    const data = await api('status?since=0');
    if (version === monitor.version) {
      monitor.epoch = data.epoch;
      monitor.cursor = data.latest;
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
  const csvRows = [['时间', '通道', '方向', 'CAN ID', '格式', 'DLC', '数据（HEX）']];
  frames.forEach((frame) => csvRows.push(rowValues(frame)));
  const csv = '\ufeff' + csvRows.map((row) => row.join(',')).join('\r\n') + '\r\n';
  const url = URL.createObjectURL(new Blob([csv], { type: 'text/csv;charset=utf-8' }));
  const link = document.createElement('a');
  link.href = url;
  link.download = 'can-frames.csv';
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
});

renderChannels(channelNames.map((name) => ({ name, rx: 0, tx: 0 })));
poll();
