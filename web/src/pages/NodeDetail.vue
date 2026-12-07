<script setup>
import { computed, onBeforeUnmount, onMounted, ref, watch } from "vue";
import Chart from "../components/Chart.vue";
import DiagDetail from "../components/DiagDetail.vue";
import Icon from "../components/Icon.vue";
import { api, aiDown, live, onEvent, idLess } from "../live.js";
import { pct, num, us, datetime, STATE_LABEL, KIND_LABEL, SEV_LABEL, eventSummary } from "../fmt.js";

const props = defineProps({ id: String });
const points = ref([]);
const events = ref([]);
const err = ref("");
const node = computed(() => live.nodes.find((n) => n.id === props.id));

let epoch = 0;
let controller = null;
let diagTimer = null;

async function loadSeries() {
  const targetId = props.id;
  const reqEpoch = epoch;
  const signal = controller?.signal;
  try {
    const res = await api(`/api/nodes/${encodeURIComponent(targetId)}/series?minutes=60&step_s=5`, { signal });
    if (reqEpoch !== epoch || props.id !== targetId) return;
    points.value = res.points;
    err.value = "";
  } catch (e) {
    if (e?.aborted || reqEpoch !== epoch || props.id !== targetId) return;
    err.value = `曲线加载失败：${e.message}`;
  }
}

async function loadEvents() {
  const targetId = props.id;
  const reqEpoch = epoch;
  const signal = controller?.signal;
  try {
    const got = (await api(`/api/nodes/${encodeURIComponent(targetId)}/events?limit=100`, { signal })).events;
    if (reqEpoch !== epoch || props.id !== targetId) return;
    const ids = new Set(events.value.map((e) => e.id));
    events.value = [...events.value, ...got.filter((e) => !ids.has(e.id))].sort((a, b) => (idLess(a.id, b.id) ? 1 : -1));
  } catch {}
}

// 相关诊断（AI 服务，最近 24 小时）
const diags = ref([]);
const diagErr = ref("");
const openDiag = ref(null);
async function loadDiags() {
  const targetId = props.id;
  const reqEpoch = epoch;
  const signal = controller?.signal;
  try {
    const res = await api(`/api/ai/diagnoses?node=${encodeURIComponent(targetId)}&hours=24&limit=50`, { signal });
    if (reqEpoch !== epoch || props.id !== targetId) return;
    diags.value = res.diagnoses;
    diagErr.value = "";
  } catch (e) {
    if (e?.aborted || reqEpoch !== epoch || props.id !== targetId) return;
    diagErr.value = aiDown(e) ? "AI 服务不可用" : `加载失败：${e.message}`;
  }
}

function resetAndLoad() {
  epoch += 1;
  controller?.abort();
  controller = new AbortController();
  clearTimeout(diagTimer);
  points.value = [];
  events.value = [];
  diags.value = [];
  err.value = "";
  diagErr.value = "";
  openDiag.value = null;
  loadSeries();
  loadEvents();
  loadDiags();
}

let timer = null;
let off = null;
onMounted(() => {
  resetAndLoad();
  timer = setInterval(loadSeries, 10000);
  off = onEvent((e) => {
    if (e.node === props.id && !events.value.some((x) => x.id === e.id)) events.value.unshift(e);
    if (e.node === props.id && e.kind === "diagnosis") {
      const targetId = props.id;
      const reqEpoch = epoch;
      clearTimeout(diagTimer);
      diagTimer = setTimeout(() => {
        if (reqEpoch === epoch && props.id === targetId) loadDiags();
      }, 300);
    }
  });
});
onBeforeUnmount(() => {
  epoch += 1;
  controller?.abort();
  clearTimeout(diagTimer);
  clearInterval(timer);
  off?.();
});
watch(
  () => props.id,
  () => {
    resetAndLoad();
  },
);

const s = (k, scale = 1) => points.value.map((p) => [p.ts, p[k] == null ? null : p[k] * scale]);
const cpuSeries = computed(() => [
  { name: "CPU", data: s("cpu") },
  { name: "可用内存", data: s("mem") },
  { name: "磁盘", data: s("disk") },
]);
const runqSeries = computed(() => [{ name: "P99（µs）", data: s("runq_p99_us") }]);
const netSeries = computed(() => [
  { name: "RTT（ms）", data: s("rtt_ms") },
  { name: "超时率", data: s("timeout_rate"), yAxisIndex: 1 },
  { name: "重传率", data: s("retrans_rate"), yAxisIndex: 1 },
]);
const trafficSeries = computed(() => [
  { name: "接收", data: s("rx_bps", 8 / 1e6) },
  { name: "发送", data: s("tx_bps", 8 / 1e6) },
]);
const pctFmt = (v) => `${Math.round(v * 100)}%`;

const toggleDiag = (id) => (openDiag.value = openDiag.value === id ? null : id);
</script>

<template>
  <div class="breadcrumb">
    <router-link to="/" class="back-link">
      <Icon name="chevron-left" :size="15" />
      <span>返回集群总览</span>
    </router-link>
  </div>

  <div v-if="!node" class="card empty">
    <Icon name="server" :size="28" style="color: var(--label-tertiary)" />
    <p class="empty-title">未找到节点 {{ id }}</p>
    <p class="empty-desc">该节点当前不在实时节点表中，可能已下线或尚未上报。</p>
  </div>

  <template v-else>
    <!-- 节点概览与评分拆解卡 -->
    <section class="card hero-card">
      <div class="hero-top">
        <div>
          <h1 class="page-title">{{ node.id }}</h1>
          <p class="page-subtitle tnum">
            {{ node.addr }} · {{ node.ncpu }} 核 · 首次登记 {{ datetime(node.first_seen_ms) }} · 当前状态始于
            {{ datetime(node.state_since_ms) }}{{ node.state_reason ? `（${node.state_reason}）` : "" }}
          </p>
        </div>
        <span class="badge" :class="node.online ? `s-${node.state}` : 's-offline'">
          <Icon :name="node.online ? `status-${node.state}` : 'status-offline'" :size="13" />
          {{ STATE_LABEL[node.state] || node.state }}{{ node.online ? "" : " · 失联" }}
        </span>
      </div>

      <!-- 实时资源摘要 -->
      <div class="live-strip">
        <div class="live-item">
          <span class="caption">当前 CPU</span>
          <strong class="tnum">{{ pct(node.cpu) }}</strong>
        </div>
        <div class="live-item">
          <span class="caption">可用内存</span>
          <strong class="tnum">{{ pct(node.mem) }}</strong>
        </div>
        <div class="live-item">
          <span class="caption">调度延迟 P99</span>
          <strong class="tnum">{{ us(node.runq_p99_us) }}</strong>
        </div>
        <div class="live-item highlight">
          <span class="caption">综合总分</span>
          <strong class="tnum">{{ num(node.score, 3) }}</strong>
        </div>
        <div class="live-item highlight">
          <span class="caption">选中概率</span>
          <strong class="tnum">{{ pct(node.prob) }}</strong>
        </div>
      </div>

      <!-- 评分因子拆解网格（响应式，避免 10 列宽表挤压） -->
      <div class="factor-grid">
        <div class="factor">
          <span class="caption">CPU 分</span>
          <span class="factor-val tnum">{{ num(node.score_parts.cpu, 3) }}</span>
        </div>
        <div class="factor">
          <span class="caption">调度延迟分</span>
          <span class="factor-val tnum">{{ num(node.score_parts.runq, 3) }}</span>
        </div>
        <div class="factor">
          <span class="caption">内存分</span>
          <span class="factor-val tnum">{{ num(node.score_parts.mem, 3) }}</span>
        </div>
        <div class="factor">
          <span class="caption">网络分{{ node.score_parts.best_nic ? ` (${node.score_parts.best_nic})` : "" }}</span>
          <span class="factor-val tnum">{{ num(node.score_parts.net, 3) }}</span>
        </div>
        <div class="factor">
          <span class="caption">慢启动系数</span>
          <span class="factor-val tnum">{{ num(node.f_slow, 3) }}</span>
        </div>
        <div class="factor">
          <span class="caption">在途系数</span>
          <span class="factor-val tnum">
            {{ num(node.inflight.f_inflight, 3) }}
            <small class="caption">({{ node.inflight.inflight }} 个)</small>
          </span>
        </div>
        <div class="factor">
          <span class="caption">超时系数 (T)</span>
          <span class="factor-val tnum">
            {{ num(node.inflight.f_timeout, 3) }}
            <small class="caption">(T={{ num(node.inflight.timeout_count) }})</small>
          </span>
        </div>
        <div class="factor">
          <span class="caption">预测系数</span>
          <span class="factor-val tnum">
            {{ num(node.f_pred ?? 1, 3) }}
            <small v-if="node.pred_cpu != null" class="caption">(预测 {{ pct(node.pred_cpu) }})</small>
          </span>
        </div>
      </div>
    </section>
  </template>

  <div v-if="err" class="notice notice-error" style="margin-top: 14px">
    <Icon name="warn" :size="16" />
    <span>{{ err }}</span>
  </div>

  <!-- 2x2 遥测曲线 -->
  <div class="charts">
    <Chart
      title="CPU / 可用内存 / 磁盘"
      subtitle="最近 1 小时 · 每 5 秒"
      :series="cpuSeries"
      :y-axes="[{ max: 1, fmt: pctFmt }]"
    />
    <Chart
      title="调度延迟 P99"
      subtitle="桶内最大 (µs)"
      :series="runqSeries"
      :y-axes="[{ name: 'µs' }]"
    />
    <Chart
      title="网卡延迟与异常率"
      subtitle="各网卡平均"
      :series="netSeries"
      :y-axes="[{ name: 'ms' }, { name: '比例', max: 1 }]"
    />
    <Chart
      title="网络吞吐流量"
      subtitle="各网卡之和 (Mbit/s)"
      :series="trafficSeries"
      :y-axes="[{ name: 'Mbit/s' }]"
    />
  </div>

  <!-- 相关诊断 -->
  <section class="card card-flush section-card">
    <div class="card-header section-pad">
      <h3>相关 AI 诊断</h3>
      <span class="caption">最近 24 小时 · 共 {{ diags.length }} 条</span>
    </div>
    <div v-if="diagErr" class="section-pad" style="padding-top: 0">
      <div class="notice">
        <Icon name="info" :size="16" />
        <span>{{ diagErr }}</span>
      </div>
    </div>
    <div v-else-if="!diags.length" class="empty">
      <p class="empty-desc">最近 24 小时内该节点暂无异常诊断记录</p>
    </div>
    <div v-else class="table-wrap">
      <table>
        <thead>
          <tr>
            <th style="width: 32px"></th>
            <th>时间</th>
            <th>严重度</th>
            <th>结论</th>
            <th>触发指标</th>
          </tr>
        </thead>
        <tbody>
          <template v-for="d in diags" :key="d.id">
            <tr
              class="click"
              tabindex="0"
              role="button"
              :aria-expanded="openDiag === d.id"
              @click="toggleDiag(d.id)"
              @keydown.enter.prevent="toggleDiag(d.id)"
              @keydown.space.prevent="toggleDiag(d.id)"
            >
              <td>
                <span class="chevron" :class="{ open: openDiag === d.id }">
                  <Icon name="chevron-right" :size="14" />
                </span>
              </td>
              <td class="num mono">{{ datetime(d.ts) }}</td>
              <td>
                <span class="badge" :class="`sev-${d.severity}`">{{ SEV_LABEL[d.severity] || d.severity }}</span>
              </td>
              <td>{{ d.summary }}</td>
              <td class="muted">{{ d.label || d.metric }}</td>
            </tr>
            <tr v-if="openDiag === d.id" class="detail-row">
              <td colspan="5"><DiagDetail :id="d.id" /></td>
            </tr>
          </template>
        </tbody>
      </table>
    </div>
  </section>

  <!-- 状态时间线 -->
  <section class="card card-flush section-card">
    <div class="card-header section-pad">
      <h3>状态时间线</h3>
      <span class="caption">共 {{ events.length }} 条</span>
    </div>
    <div v-if="!events.length" class="empty">
      <p class="empty-desc">暂无状态变更事件</p>
    </div>
    <div v-else class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>时间</th>
            <th>事件类型</th>
            <th>详情</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="e in events" :key="e.id">
            <td class="num mono">{{ datetime(e.ts) }}</td>
            <td>
              <span class="badge" :class="`k-${e.kind}`">{{ KIND_LABEL[e.kind] || e.kind }}</span>
            </td>
            <td>{{ eventSummary(e) }}</td>
          </tr>
        </tbody>
      </table>
    </div>
  </section>
</template>

<style scoped>
.breadcrumb {
  margin-bottom: 14px;
}

.back-link {
  display: inline-flex;
  align-items: center;
  gap: 4px;
  font-size: 13.5px;
  font-weight: 500;
  color: var(--accent);
  padding: 4px 8px 4px 4px;
  border-radius: var(--radius-sm);
  margin-left: -6px;
}

.back-link:hover {
  background: var(--accent-soft);
}

.hero-card {
  display: flex;
  flex-direction: column;
  gap: 16px;
}

.hero-top {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 14px;
  flex-wrap: wrap;
}

.live-strip {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  gap: 10px;
}

.live-item {
  padding: 10px 12px;
  border-radius: var(--radius-sm);
  background: var(--bg-surface-secondary);
  display: flex;
  flex-direction: column;
  gap: 3px;
}

.live-item strong {
  font-size: 17px;
  font-weight: 700;
  letter-spacing: -0.015em;
  color: var(--label-primary);
}

.live-item.highlight {
  background: var(--accent-soft);
}

.live-item.highlight strong {
  color: var(--accent);
}

.factor-grid {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 10px 14px;
  padding-top: 12px;
  border-top: 1px solid var(--separator);
}

.factor {
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.factor-val {
  font-size: 14px;
  font-weight: 600;
  color: var(--label-primary);
}

.section-card {
  margin-top: 18px;
}

.section-pad {
  padding: 16px 20px 12px;
  margin-bottom: 0;
}

@media (max-width: 900px) {
  .live-strip {
    grid-template-columns: repeat(3, minmax(0, 1fr));
  }
  .factor-grid {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}

@media (max-width: 560px) {
  .live-strip {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}
</style>
