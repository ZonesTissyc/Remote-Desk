<script setup lang="ts">
import { onMounted, onUnmounted, ref } from "vue";

type Key = { id: number; name: string; prefix: string; createdAt: string; lastUsed: string; revoked: boolean };
type Activity = { keyId: number; host: string; startedAt: string; toHost: number; toViewer: number };
type Share = Activity & { id: string; viewers: number };
type Usage = Activity & { session: string; endedAt: string; reason: string };
type Page = "keys" | "shares" | "usage" | "transport";
type TransportMode = "tcp" | "kcp";
type TransportSettings = { mode: TransportMode };

const tabs: { id: Page; label: string }[] = [
  { id: "keys", label: "API Key" }, { id: "shares", label: "在线会话" }, { id: "usage", label: "使用记录" },
  { id: "transport", label: "传输设置" },
];
const page = ref<Page>("keys");
const ready = ref(false);
const loggedIn = ref(false);
const busy = ref(false);
const message = ref("");
const user = ref("admin");
const password = ref("");
const name = ref("");
const token = ref("");
const keys = ref<Key[]>([]);
const shares = ref<Share[]>([]);
const usage = ref<Usage[]>([]);
const filterKey = ref("");
const from = ref("");
const through = ref("");
const savedTransport = ref<TransportMode>();
const selectedTransport = ref<TransportMode>();
let refresh: number;

async function api<T>(path: string, method = "GET", body?: object): Promise<T> {
  const response = await fetch("/api/admin/" + path, {
    method, headers: body ? { "Content-Type": "application/json" } : undefined,
    body: body ? JSON.stringify(body) : undefined,
  });
  if (response.status === 401) {
    loggedIn.value = false;
    token.value = "";
    throw new Error(path === "login" ? "账号或密码错误。" : "请重新登录。");
  }
  if (!response.ok) {
    throw new Error(response.status === 429 ? "尝试次数过多，请稍后重试。" : "操作失败，请重试。");
  }
  return response.status === 204 ? undefined as T : await response.json() as T;
}

async function request(action: () => Promise<void>) {
  busy.value = true;
  message.value = "";
  try { await action(); }
  catch (error) { message.value = (error as Error).message; }
  finally { busy.value = false; }
}

async function load(selected: Page) {
  if (selected === "keys") keys.value = await api<Key[]>("keys");
  if (selected === "shares") shares.value = await api<Share[]>("shares");
  if (selected === "transport") {
    savedTransport.value = selectedTransport.value = (await api<TransportSettings>("transport")).mode;
  }
  if (selected === "usage") {
    const params = new URLSearchParams();
    if (filterKey.value) params.set("key", filterKey.value);
    if (from.value) params.set("from", from.value);
    if (through.value) params.set("through", through.value);
    usage.value = await api<Usage[]>("usage?" + params.toString());
  }
}

async function login() {
  await request(async () => {
    try {
      await api("login", "POST", { user: user.value, password: password.value });
    } finally { password.value = ""; }
    page.value = "keys";
    await load("keys");
    loggedIn.value = true;
  });
}

async function createKey() {
  await request(async () => {
    const created = await api<Key & { token: string }>("keys", "POST", { name: name.value.trim() });
    token.value = created.token;
    name.value = "";
    await load("keys");
  });
}

function changePage(selected: Page) {
  if (selected === "transport") savedTransport.value = selectedTransport.value = undefined;
  page.value = selected;
  void request(() => load(selected));
}

async function saveTransport() {
  await request(async () => {
    const settings = await api<TransportSettings>("transport", "PUT", { mode: selectedTransport.value });
    savedTransport.value = selectedTransport.value = settings.mode;
  });
}

function remove(path: string, prompt: string) {
  if (window.confirm(prompt)) {
    void request(async () => {
      await api(path, "DELETE");
      await load(page.value);
    });
  }
}

function keyName(id: number) {
  return keys.value.find(key => key.id === id)?.name ?? "#" + id;
}

function date(time: string) {
  return time ? new Date(time).toLocaleString("zh-CN", { hour12: false }) : "—";
}

function duration(start: string, end?: string) {
  const seconds = Math.max(0, Math.floor(((end ? Date.parse(end) : Date.now()) - Date.parse(start)) / 1000));
  const minutes = Math.floor(seconds / 60);
  return minutes ? `${minutes} 分 ${seconds % 60} 秒` : `${seconds} 秒`;
}

function bytes(size: number) {
  if (size < 1024) return `${size} B`;
  if (size < 1024 ** 2) return `${(size / 1024).toFixed(1)} KiB`;
  return `${(size / 1024 ** 2).toFixed(1)} MiB`;
}

const reasons: Record<string, string> = {
  key_revoked: "Key 已撤销", admin_stopped: "管理员结束", host_stopped: "被控端离线或停止共享",
  connection_closed: "连接关闭", host_attach_failed: "被控端接入失败", host_offline: "被控端离线",
};

onMounted(async () => {
  try {
    await load("keys");
    loggedIn.value = true;
  } catch {
    loggedIn.value = false;
  } finally { ready.value = true; }
  refresh = window.setInterval(() => {
    if (loggedIn.value && page.value === "shares" && !busy.value) {
      void load("shares").catch(error => { message.value = error.message; });
    }
  }, 3000);
});
onUnmounted(() => window.clearInterval(refresh));
</script>

<template>
  <header class="header">
    <div class="shell header-content">
      <strong>远程桌面</strong>
      <span>中转管理</span>
      <button v-if="loggedIn" class="logout" @click="request(async () => {
        await api('logout', 'POST'); loggedIn = false; token = '';
      })">退出</button>
    </div>
  </header>
  <main v-if="ready" class="shell">
    <form v-if="!loggedIn" class="sign-in" @submit.prevent="login">
      <h1>管理员登录</h1>
      <label>账号 <input v-model="user" required autocomplete="username"></label>
      <label>密码 <input v-model="password" required type="password" autocomplete="current-password"></label>
      <button class="primary" :disabled="busy">登录</button>
      <p v-if="message" role="alert" class="error">{{ message }}</p>
    </form>
    <template v-else>
      <nav class="navigation" aria-label="后台导航">
        <button v-for="tab in tabs" :key="tab.id" :aria-current="page === tab.id ? 'page' : undefined"
          @click="changePage(tab.id)">{{ tab.label }}</button>
      </nav>
      <p v-if="message" role="alert" class="error">{{ message }}</p>
      <section v-if="page === 'keys'">
        <h1>API Key</h1>
        <form class="toolbar" @submit.prevent="createKey">
          <label>Key 名称 <input v-model="name" placeholder="例如测试组" required maxlength="50"></label>
          <button class="primary" :disabled="busy">创建 Key</button>
        </form>
        <div v-if="token" class="secret">
          <label>新 Key（仅显示一次） <input :value="token" readonly @click="($event.target as HTMLInputElement).select()"></label>
          <button @click="token = ''">关闭</button>
        </div>
        <div class="table-wrap">
          <table>
            <thead><tr><th>名称</th><th>前缀</th><th>创建时间</th><th>最近使用</th><th>状态</th><th>操作</th></tr></thead>
            <tbody>
              <tr v-for="key in keys" :key="key.id">
                <td>{{ key.name }}</td><td><code>{{ key.prefix }}</code></td><td>{{ date(key.createdAt) }}</td>
                <td>{{ date(key.lastUsed) }}</td><td>{{ key.revoked ? "已撤销" : "有效" }}</td>
                <td><button v-if="!key.revoked" class="link" :disabled="busy"
                  @click="remove('keys/' + key.id, '撤销后会断开该 Key 下的共享，确定撤销？')">撤销</button></td>
              </tr>
              <tr v-if="!keys.length"><td colspan="6" class="no-data">还没有 API Key</td></tr>
            </tbody>
          </table>
        </div>
      </section>
      <section v-else-if="page === 'shares'">
        <h1>在线会话</h1>
        <div class="table-wrap">
          <table>
            <thead><tr><th>被控端</th><th>API Key</th><th>主控数</th><th>已共享</th><th>流量</th><th>操作</th></tr></thead>
            <tbody>
              <tr v-for="share in shares" :key="share.id">
                <td>{{ share.host }}</td><td>{{ keyName(share.keyId) }}</td><td>{{ share.viewers }}</td>
                <td>{{ duration(share.startedAt) }}</td><td>{{ bytes(share.toHost + share.toViewer) }}</td>
                <td><button class="link" :disabled="busy"
                  @click="remove('shares/' + share.id, '确定结束这次共享？')">结束共享</button></td>
              </tr>
              <tr v-if="!shares.length"><td colspan="6" class="no-data">当前没有共享</td></tr>
            </tbody>
          </table>
        </div>
      </section>
      <section v-else-if="page === 'transport'">
        <h1>传输设置</h1>
        <p>更改在新连接时生效。客户端不支持 KCP 或 UDP 不可达时使用 TCP。</p>
        <form class="toolbar" @submit.prevent="saveTransport">
          <label>远控数据传输
            <select v-model="selectedTransport" :disabled="busy || !savedTransport">
              <option value="tcp">TCP</option>
              <option value="kcp">KCP（UDP）</option>
            </select>
          </label>
          <button class="primary" :disabled="busy || !savedTransport || selectedTransport === savedTransport">保存</button>
          <span v-if="savedTransport" role="status">当前设置 {{ savedTransport === "kcp" ? "KCP（UDP）" : "TCP" }}</span>
        </form>
      </section>
      <section v-else>
        <h1>使用记录</h1>
        <form class="toolbar" @submit.prevent="request(() => load('usage'))">
          <label>API Key <select v-model="filterKey"><option value="">全部</option>
            <option v-for="key in keys" :key="key.id" :value="String(key.id)">{{ key.name }}</option>
          </select></label>
          <label>起始日期（UTC） <input v-model="from" type="date"></label>
          <label>结束日期（UTC） <input v-model="through" type="date" :min="from"></label>
          <button class="primary" :disabled="busy">筛选</button>
        </form>
        <div class="table-wrap">
          <table>
            <thead><tr><th>被控端</th><th>API Key</th><th>开始</th><th>结束</th><th>时长</th>
              <th>发往被控端</th><th>发往主控端</th><th>断开原因</th></tr></thead>
            <tbody>
              <tr v-for="item in usage" :key="item.session">
                <td>{{ item.host }}</td><td>{{ keyName(item.keyId) }}</td><td>{{ date(item.startedAt) }}</td>
                <td>{{ date(item.endedAt) }}</td><td>{{ duration(item.startedAt, item.endedAt) }}</td>
                <td>{{ bytes(item.toHost) }}</td><td>{{ bytes(item.toViewer) }}</td>
                <td>{{ reasons[item.reason] ?? item.reason }}</td>
              </tr>
              <tr v-if="!usage.length"><td colspan="8" class="no-data">没有符合条件的记录</td></tr>
            </tbody>
          </table>
        </div>
      </section>
    </template>
  </main>
</template>
