<script setup>
import { computed, onBeforeUnmount, onMounted, ref } from "vue";
import { api, live } from "../live.js";
import { pct, num, us, ago, STATE_LABEL } from "../fmt.js";
import Icon from "../components/Icon.vue";

const nodes = computed(() => live.nodes);

const totals = computed(() => {
  const c = { total: live.nodes.length, online: 0, normal: 0, slow_start: 0, evicted: 0, rescue: 0 };
  for (const n of live.nodes) {
    if (n.online) c.online++;
    c[n.state] = (c[n.state] || 0) + 1;
  }
  return c;
});

// 签名组件：集群调度选中概率分布带（macOS Storage 风格）
const ribbonColors = [
  "var(--chart-1)",
  "var(--chart-2)",
  "var(--chart-4)",
  "var(--chart-3)",
  "var(--chart-6)",
  "var(--chart-5)",
];

const probSegments = computed(() =>
  nodes.value
    .filter((n) => (n.prob || 0) > 0)
    .map((n, i) => ({
      id: n.id,
      prob: n.prob,
      pctWidth: Math.max(0.5, n.prob * 100),
      color: ribbonColors[i % ribbonColors.length],
    })),
);

// 负载预测：Manager 节点 JSON 里有 pred_cpu 表示预测正在参与调度（推送开启）；
// 推送关闭时 Manager 没有预测，改读 AI 服务算出的值（ai:pred），标注“未参与调度”。AI 不可用时显示 —
const aiPred = ref({});
let predTimer = null;
async function loadPred() {
  try {
    aiPred.value = (await api("/api/ai/predictions")).nodes || {};
  } catch {
    aiPred.value = {};
  }
}
onMounted(() => {
  loadPred();
  predTimer = setInterval(loadPred, 5000);
});
onBeforeUnmount(() => clearInterval(predTimer));

function predText(n) {
  if (n.pred_cpu != null) return `${pct(n.pred_cpu)} · f_pred ${num(n.f_pred, 2)}`;
  const p = aiPred.value[n.id];
  if (p && p.fresh && p.cpu_busy_30s != null) return `${pct(p.cpu_busy_30s)} · 未参与调度`;
  return "—";
}

const stateClass = (n) => (n.online ? `s-${n.state}` : "s-offline");
const stateIcon = (n) => (n.online ? `status-${n.state}` : "status-offline");
const stateText = (n) => (n.online ? STATE_LABEL[n.state] || n.state : `${STATE_LABEL[n.state] || n.state} · 失联`);
</script>

<template>
  <div class="page-header">
    <div>
      <h1 class="page-title">集群总览</h1>
      <p class="page-subtitle">实时节点遥测、负载评分与智能调度权重分布</p>
    </div>
  </div>

  <!-- 集群状态概览条 -->
  <section class="summary-strip" aria-label="集群节点统计">
    <div class="stat-tile card">
      <span class="eyebrow">在线节点</span>
      <div class="stat-val tnum">
        {{ totals.online }}<span class="stat-denom"> / {{ totals.total }}</span>
      </div>
    </div>
    <div class="stat-tile card">
      <span class="eyebrow">正常调度</span>
      <div class="stat-val tnum stat-ok">{{ totals.normal }}</div>
    </div>
    <div class="stat-tile card">
      <span class="eyebrow">慢启动</span>
      <div class="stat-val tnum stat-info">{{ totals.slow_start }}</div>
    </div>
    <div class="stat-tile card">
      <span class="eyebrow">急救中</span>
      <div class="stat-val tnum stat-rescue">{{ totals.rescue }}</div>
    </div>
    <div class="stat-tile card">
      <span class="eyebrow">已剔除</span>
      <div class="stat-val tnum stat-bad">{{ totals.evicted }}</div>
    </div>
  </section>

  <!-- 签名视觉：调度权重分布带 -->
  <section v-if="probSegments.length" class="card ribbon-card" aria-label="调度权重分布">
    <div class="ribbon-head">
      <span class="section-title" style="margin: 0">调度选中概率分布</span>
      <span class="caption">实时分配权重占比</span>
    </div>
    <div class="ribbon-track" role="img" aria-label="各节点调度选中概率占比">
      <router-link
        v-for="seg in probSegments"
        :key="seg.id"
        :to="`/nodes/${encodeURIComponent(seg.id)}`"
        class="ribbon-seg"
        :style="{ width: `${seg.pctWidth}%`, background: seg.color }"
        :title="`${seg.id}：选中概率 ${pct(seg.prob)}`"
      ></router-link>
    </div>
    <div class="ribbon-legend">
      <router-link
        v-for="seg in probSegments"
        :key="seg.id"
        :to="`/nodes/${encodeURIComponent(seg.id)}`"
        class="legend-item"
      >
        <i class="legend-dot" :style="{ background: seg.color }"></i>
        <span class="legend-name">{{ seg.id }}</span>
        <span class="legend-val tnum">{{ pct(seg.prob) }}</span>
      </router-link>
    </div>
  </section>

  <!-- 节点空状态 -->
  <div v-if="!nodes.length" class="card empty">
    <Icon name="server" :size="28" style="color: var(--label-tertiary)" />
    <p class="empty-title">暂无节点上报数据</p>
    <p class="empty-desc">等待 Manager 推送节点快照，或确认 Worker 节点已启动并连接到集群。</p>
  </div>

  <!-- 节点遥测卡片网格 -->
  <div v-else class="node-grid">
    <router-link
      v-for="n in nodes"
      :key="n.id"
      :to="`/nodes/${encodeURIComponent(n.id)}`"
      class="node-card card"
    >
      <div class="node-top">
        <div class="node-ident">
          <h3 class="node-name">{{ n.id }}</h3>
          <div class="caption tnum">
            {{ n.addr }} · {{ n.ncpu }} 核 · {{ n.online ? `${n.age_ms} ms 前` : ago(n.last_seen_ms) }}
          </div>
        </div>
        <span class="badge" :class="stateClass(n)">
          <Icon :name="stateIcon(n)" :size="13" />
          {{ stateText(n) }}
        </span>
      </div>

      <!-- 核心调度指标 -->
      <div class="kpi-row">
        <div class="kpi">
          <span class="caption">选中概率</span>
          <span class="kpi-num tnum">{{ pct(n.prob) }}</span>
        </div>
        <div class="kpi">
          <span class="caption">综合评分</span>
          <span class="kpi-num tnum">{{ num(n.score, 3) }}</span>
        </div>
        <Icon name="chevron-right" :size="16" class="node-arrow" />
      </div>

      <div class="prob-bar" :title="`选中概率 ${pct(n.prob)}`">
        <i :style="{ width: `${Math.min(100, (n.prob || 0) * 100).toFixed(1)}%` }"></i>
      </div>

      <dl class="kv node-kv">
        <dt>CPU 忙碌度</dt>
        <dd>{{ pct(n.cpu) }}</dd>
        <dt>可用内存</dt>
        <dd>{{ pct(n.mem) }}</dd>
        <dt>调度延迟 P99</dt>
        <dd>{{ us(n.runq_p99_us) }}</dd>
        <dt>在途任务</dt>
        <dd>{{ n.inflight.inflight }}（T {{ num(n.inflight.timeout_count) }}）</dd>
        <dt>预测 30 秒 CPU</dt>
        <dd
          :class="{ warn: n.f_pred != null && n.f_pred < 1 }"
          title="AI 负载预测（Holt），f_pred < 1 时该节点权重下调"
        >
          {{ predText(n) }}
        </dd>
        <template v-for="c in n.nics" :key="c.name">
          <dt class="mono" style="font-size: 12px">{{ c.name }}</dt>
          <dd>{{ num(c.rtt_ms, 1) }} ms · 超时 {{ pct(c.timeout_rate) }}</dd>
        </template>
        <template v-if="n.state_reason">
          <dt>状态原因</dt>
          <dd class="reason-val">{{ n.state_reason }}</dd>
        </template>
      </dl>
    </router-link>
  </div>
</template>

<style scoped>
.summary-strip {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  gap: 12px;
  margin-bottom: 16px;
}

.stat-tile {
  padding: 14px 16px;
  display: flex;
  flex-direction: column;
  gap: 6px;
}

.stat-val {
  font-size: 24px;
  font-weight: 700;
  letter-spacing: -0.02em;
  line-height: 1.15;
  color: var(--label-primary);
}

.stat-denom {
  font-size: 15px;
  font-weight: 500;
  color: var(--label-tertiary);
}

.stat-ok { color: var(--ok-fg); }
.stat-info { color: var(--info-fg); }
.stat-rescue { color: var(--rescue-fg); }
.stat-bad { color: var(--bad-fg); }

/* Signature Scheduling Ribbon */
.ribbon-card {
  padding: 16px 20px;
  margin-bottom: 18px;
}

.ribbon-head {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 10px;
  margin-bottom: 10px;
}

.ribbon-track {
  display: flex;
  height: 12px;
  border-radius: 6px;
  overflow: hidden;
  background: var(--bg-surface-secondary);
  gap: 2px;
}

.ribbon-seg {
  display: block;
  height: 100%;
  transition: width 0.3s ease, opacity 0.15s ease;
}

.ribbon-seg:first-child {
  border-radius: 6px 0 0 6px;
}

.ribbon-seg:last-child {
  border-radius: 0 6px 6px 0;
}

.ribbon-seg:hover {
  opacity: 0.85;
}

.ribbon-legend {
  display: flex;
  flex-wrap: wrap;
  gap: 10px 18px;
  margin-top: 10px;
}

.legend-item {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  font-size: 12.5px;
  color: var(--label-secondary);
}

.legend-item:hover {
  color: var(--label-primary);
}

.legend-dot {
  width: 8px;
  height: 8px;
  border-radius: 50%;
  flex-shrink: 0;
}

.legend-name {
  font-weight: 500;
}

.legend-val {
  color: var(--label-tertiary);
}

/* Node Cards */
.node-grid {
  display: grid;
  grid-template-columns: repeat(auto-fill, minmax(330px, 1fr));
  gap: 16px;
}

.node-card {
  display: flex;
  flex-direction: column;
  gap: 12px;
  transition: box-shadow 0.18s ease, transform 0.18s ease;
}

.node-card:hover {
  box-shadow: var(--shadow-card-hover);
  transform: translateY(-1px);
}

.node-top {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 10px;
}

.node-ident {
  min-width: 0;
}

.node-name {
  margin: 0 0 2px;
  font-size: 16px;
  font-weight: 600;
  letter-spacing: -0.015em;
  color: var(--label-primary);
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.kpi-row {
  display: flex;
  align-items: center;
  gap: 20px;
  padding: 10px 12px;
  border-radius: var(--radius-sm);
  background: var(--bg-surface-secondary);
}

.kpi {
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.kpi-num {
  font-size: 18px;
  font-weight: 700;
  letter-spacing: -0.02em;
  color: var(--label-primary);
}

.node-arrow {
  margin-left: auto;
  color: var(--label-tertiary);
  transition: transform 0.15s ease, color 0.15s ease;
}

.node-card:hover .node-arrow {
  transform: translateX(2px);
  color: var(--accent);
}

.prob-bar {
  height: 5px;
  background: var(--bg-surface-secondary);
  border-radius: 3px;
  overflow: hidden;
  margin-top: -4px;
}

.prob-bar > i {
  display: block;
  height: 100%;
  background: var(--accent);
  border-radius: 3px;
  transition: width 0.3s ease;
}

.node-kv {
  padding-top: 8px;
  border-top: 1px solid var(--separator);
}

.reason-val {
  color: var(--warn-fg);
}

@media (max-width: 900px) {
  .summary-strip {
    grid-template-columns: repeat(3, minmax(0, 1fr));
  }
}

@media (max-width: 560px) {
  .summary-strip {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
  .node-grid {
    grid-template-columns: 1fr;
  }
}
</style>
