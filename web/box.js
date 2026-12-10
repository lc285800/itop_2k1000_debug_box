(() => {
  const get = (id) => document.getElementById(id);
  const connection = get("box-connection");
  const result = get("box-result");
  const buzzerButton = get("test-buzzer");
  const beijingClock = new Intl.DateTimeFormat("zh-CN", {
    timeZone: "Asia/Shanghai",
    year: "numeric",
    month: "2-digit",
    day: "2-digit",
    hour: "2-digit",
    minute: "2-digit",
    second: "2-digit",
    hourCycle: "h23",
  });
  let timer;
  let posting = false;
  let refreshing = false;
  let actionError = "";

  function showResult(message, failed) {
    result.textContent = message;
    result.classList.toggle("bad", failed);
  }

  async function refresh() {
    clearTimeout(timer);
    refreshing = true;
    let pollInterval = 1000;
    try {
      const response = await fetch("/api/box/status");
      if (!response.ok) throw new Error();
      const status = await response.json();
      connection.textContent = status.demo ? "演示模式" : "已连接";
      connection.className = status.demo ? "pill demo" : "pill good";
      get("box-temp").textContent = status.temperature === null
        ? "读取失败"
        : `${status.temperature.toFixed(1)} °C`;
      get("fan-state").textContent = status.fan
        ? (status.fan.enabled ? "已启用" : "未启用")
        : "未配置或读取失败";
      get("fan-duty").textContent = status.fan?.enabled && status.fan.duty !== null
        ? `${status.fan.duty.toFixed(2)}%`
        : "—";
      get("system-time").textContent = beijingClock.format(status.systemTime * 1000);
      get("clock-sync").textContent = status.synchronized === null
        ? "未知"
        : status.synchronized ? "已同步" : "未同步";
      const rtcTime = status.rtc0 ? Date.parse(status.rtc0.replace(" ", "T") + "Z") : NaN;
      get("rtc0").textContent = Number.isFinite(rtcTime) ? beijingClock.format(rtcTime) : "读取失败";
      buzzerButton.disabled = posting || Boolean(status.running) || !status.buzzer;
      if (!posting) {
        if (actionError) showResult(actionError, true);
        else if (status.running === "buzzer") showResult("正在试鸣…", false);
        else if (status.result) showResult(status.result, !status.successful);
        else if (!status.buzzer) showResult("蜂鸣器接口不可用。", true);
        else showResult("", false);
      }
      if (status.running) pollInterval = 150;
    } catch {
      connection.textContent = "连接失败";
      connection.className = "pill bad";
      buzzerButton.disabled = true;
      showResult("连接失败。", true);
      for (const id of ["box-temp", "fan-state", "fan-duty", "system-time", "clock-sync", "rtc0"]) {
        get(id).textContent = "—";
      }
    } finally {
      refreshing = false;
      if (!posting) timer = setTimeout(refresh, pollInterval);
    }
  }

  async function runTest() {
    clearTimeout(timer);
    posting = true;
    actionError = "";
    showResult("正在试鸣…", false);
    buzzerButton.disabled = true;
    try {
      const response = await fetch("/api/box/test", {
        method: "POST",
        headers: { "X-Debug-Box": "1" },
        body: "buzzer",
      });
      if (!response.ok) {
        const error = await response.json();
        actionError = error.error || "短测请求失败。";
      }
    } catch {
      actionError = "短测请求失败。";
    } finally {
      posting = false;
      if (!refreshing) refresh();
    }
  }

  buzzerButton.addEventListener("click", runTest);
  refresh();
})();
