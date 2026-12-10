(() => {
  const state = document.getElementById("wifi-state");
  const ssid = document.getElementById("wifi-ssid");
  const address = document.getElementById("wifi-address");
  const hotspot = document.getElementById("wifi-hotspot");
  const password = document.getElementById("wifi-password");
  const passwordField = document.getElementById("wifi-password-field");
  const scan = document.getElementById("wifi-scan");
  const connect = document.getElementById("wifi-connect");
  const result = document.getElementById("wifi-result");
  const security = { open: "开放", psk: "WPA/WPA2 个人", unsupported: "暂不支持" };
  const decoder = new TextDecoder();
  let status;
  let sending = false;
  let listKey;
  let localError = "";

  function name(hex) {
    return decoder.decode(Uint8Array.from(hex.match(/../g) || [], (pair) => parseInt(pair, 16)));
  }

  function optionValue(ap) {
    return `${ap.ssid}:${ap.security}`;
  }

  function selected() {
    return status?.aps.find((ap) => optionValue(ap) === hotspot.value && ap.security !== "unsupported");
  }

  function render() {
    const busy = sending || (status && status.operation !== "idle");
    state.textContent = !status ? "服务未连接" : !status.available ? "Wi-Fi 不可用" :
      status.connected ? "已连接" : "未连接";
    state.classList.toggle("good", Boolean(status?.connected));
    state.classList.toggle("bad", !status?.available);
    ssid.textContent = status?.connected ? name(status.ssid) || "—" : "—";
    address.textContent = status?.connected ? status.address || "正在获取 IP" : "—";
    const aps = status?.aps || [];
    const key = JSON.stringify(aps);
    if (key !== listKey) {
      const previous = hotspot.value;
      hotspot.replaceChildren(new Option(aps.length ? "请选择热点" : "请搜索热点", ""));
      for (const ap of aps) {
        const option = new Option(`${name(ap.ssid)} · ${security[ap.security]}${ap.saved ? " · 已配置" : ""}`, optionValue(ap));
        option.disabled = ap.security === "unsupported";
        hotspot.append(option);
      }
      hotspot.value = aps.some((ap) => optionValue(ap) === previous && ap.security !== "unsupported") ? previous : "";
      listKey = key;
    }
    const ap = selected();
    scan.disabled = !status?.available || busy;
    hotspot.disabled = !status?.available || busy || !aps.length;
    connect.disabled = !status?.available || busy || !ap;
    passwordField.hidden = ap?.security === "open";
    password.disabled = connect.disabled || ap.security !== "psk";
    password.placeholder = ap?.saved ? "留空使用已配置密码" : "";
    result.classList.toggle("bad", Boolean(localError || status?.failed));
    result.textContent = localError || (status?.operation === "scan" ? "正在搜索热点…" :
      status?.operation === "connect" ? "正在连接热点并获取 IP 地址…" : status?.message || "");
  }

  async function refresh() {
    try {
      const response = await fetch("/api/wifi/status", { cache: "no-store" });
      if (!response.ok) throw new Error();
      status = await response.json();
    } catch {
      status = undefined;
    }
    render();
  }

  async function action(command, body) {
    sending = true;
    localError = "";
    render();
    try {
      const response = await fetch(`/api/wifi/${command}`, {
        method: "POST",
        headers: { "X-Debug-Box": "1", "Content-Type": "text/plain" },
        body,
      });
      const reply = await response.json();
      if (!response.ok) localError = reply.error || "操作失败，请重试。";
    } catch {
      localError = "无法连接调试盒，请重试。";
    }
    await refresh();
    sending = false;
    render();
  }

  hotspot.addEventListener("change", () => {
    password.value = "";
    localError = "";
    render();
  });
  scan.addEventListener("click", () => action("scan", "wlan0"));
  document.getElementById("wifi-form").addEventListener("submit", (event) => {
    event.preventDefault();
    const ap = selected();
    if (!ap || connect.disabled) return;
    const secret = ap.security === "psk" ? password.value : "";
    const valid = /^[ -~]{8,63}$/.test(secret) || /^[a-fA-F0-9]{64}$/.test(secret);
    if (ap.security === "psk" && !(valid || (!secret && ap.saved))) {
      localError = "请输入 8–63 位可打印 ASCII 字符的密码，或 64 位十六进制密钥。";
      render();
      password.focus();
      return;
    }
    const encoded = Array.from(new TextEncoder().encode(secret), (byte) => byte.toString(16).padStart(2, "0")).join("");
    password.value = "";
    action("connect", `${ap.ssid} ${ap.security} ${encoded || "-"}`);
  });

  async function poll() {
    if (!sending) await refresh();
    setTimeout(poll, 800);
  }

  poll();
})();
