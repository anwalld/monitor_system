<script setup>
import { computed, onMounted, ref } from "vue";
import { api, aiDown } from "../live.js";
import { datetime, llmReason, num } from "../fmt.js";
import Icon from "../components/Icon.vue";

const s = ref(null);
const health = ref(null);
const vendor = ref("");
const model = ref("");
const err = ref("");
const down = ref(false);
const saved = ref("");
const keyInput = ref("");

async function load() {
  try {
    s.value = await api("/api/ai/settings");
    vendor.value = s.value.vendor;
    model.value = s.value.model;
    health.value = await api("/api/ai/health");
    err.value = "";
    down.value = false;
  } catch (e) {
    down.value = aiDown(e);
    err.value = e.message;
  }
}
onMounted(load);

const current = computed(() => s.value?.vendors.find((v) => v.name === vendor.value));

function pickVendor(name) {
  vendor.value = name;
  const v = s.value.vendors.find((x) => x.name === name);
  model.value = v && v.models.includes(model.value) ? model.value : v?.models[0] || "";
}

async function save(clearKey = false) {
  saved.value = "";
  const body = { vendor: vendor.value, model: model.value };
  if (keyInput.value.trim()) body.api_key = keyInput.value.trim();
  if (clearKey) body.clear_key = true;
  try {
    s.value = await api("/api/ai/settings", { method: "PUT", body });
    keyInput.value = "";
    health.value = await api("/api/ai/health");
    saved.value = clearKey ? "已移除看板保存的 Key" : "已保存，下一次诊断生效";
    err.value = "";
  } catch (e) {
    down.value = aiDown(e);
    err.value = e.message;
  }
}
</script>

<template>
  <div class="page-header">
    <div>
      <h1 class="page-title">系统设置</h1>
      <p class="page-subtitle">配置 AI 诊断模型、查看负载预测精度与运行日报定时任务</p>
    </div>
  </div>

  <div v-if="down" class="notice">
    <Icon name="warn" :size="17" />
    <span>AI 服务当前不可用（{{ err }}）。节点调度与其他页面不受影响。</span>
  </div>

  <div v-else-if="!s" class="card empty">
    <p class="empty-desc">{{ err ? `加载失败：${err}` : "正在读取配置…" }}</p>
  </div>

  <div v-else class="settings-stack">
    <!-- 分组 1：LLM 厂商与模型 -->
    <section class="settings-group">
      <header class="group-header">
        <h2 class="section-title" style="margin: 0">LLM 厂商与模型</h2>
        <p class="caption">
          仅发送指标和事件，不含任务命令和输出。API Key 可在此填写（保存在服务器 Redis，之后不再明文显示），也可配置在
          <code class="inline-code">deploy/.env</code>；两处同时存在时优先使用此处填写的值。
        </p>
      </header>

      <div class="card card-flush">
        <div class="inset-list" role="radiogroup" aria-label="选择 LLM 厂商">
          <label class="inset-row radio-row" :class="{ selected: vendor === '' }">
            <input type="radio" name="vendor" :checked="vendor === ''" @change="pickVendor('')" />
            <div class="radio-body">
              <span class="radio-title">不启用 LLM</span>
              <span class="caption">仅展示规则与统计异常结果</span>
            </div>
          </label>

          <label
            v-for="v in s.vendors"
            :key="v.name"
            class="inset-row radio-row"
            :class="{ selected: vendor === v.name }"
          >
            <input type="radio" name="vendor" :checked="vendor === v.name" @change="pickVendor(v.name)" />
            <div class="radio-body">
              <span class="radio-title">{{ v.label }}</span>
              <span class="caption">
                {{
                  v.key_configured
                    ? `已配置（${v.key_source === "ui" ? "看板填写" : ".env"} · ${v.key_hint}）`
                    : "未配置 API Key"
                }}
              </span>
            </div>
            <span class="badge" :class="v.key_configured ? 's-normal' : 's-offline'">
              {{ v.key_configured ? "已就绪" : "缺 Key" }}
            </span>
          </label>
        </div>

        <div v-if="current" class="form-rows">
          <div class="form-row">
            <label for="model-select" class="form-label">模型</label>
            <select id="model-select" v-model="model">
              <option v-for="m in current.models" :key="m" :value="m">{{ m }}</option>
            </select>
          </div>

          <div class="form-row">
            <label for="api-key-input" class="form-label">API Key</label>
            <div class="key-field">
              <input
                id="api-key-input"
                v-model="keyInput"
                type="password"
                autocomplete="off"
                :placeholder="current.key_configured ? '已配置，留空则保持不变' : `填写 ${current.label} 的 API Key`"
              />
              <button
                v-if="current.key_source === 'ui'"
                type="button"
                class="btn-destructive"
                @click="save(true)"
              >
                删除已填 Key
              </button>
            </div>
          </div>
        </div>

        <div class="form-footer">
          <button type="button" class="btn-primary" @click="save()">保存更改</button>
          <span v-if="saved" class="save-ok">{{ saved }}</span>
          <span v-if="err" class="save-err">保存失败：{{ err }}</span>
        </div>
      </div>

      <!-- 运行状态摘要 -->
      <div class="status-card card">
        <div class="status-line tnum">
          <span class="caption">当前状态</span>
          <strong>{{ s.enabled ? `已启用 ${s.vendor} / ${s.model}` : llmReason(s.reason) }}</strong>
        </div>
        <div v-if="health" class="status-metrics tnum">
          <span>今日 Token：<strong>{{ health.tokens_today ?? "?" }} / {{ health.budget }}</strong></span>
          <span>检测节点：<strong>{{ health.nodes }}</strong></span>
          <span>累计异常：<strong>{{ health.anomalies_total }}</strong></span>
          <span>累计诊断：<strong>{{ health.diagnoses_total }}</strong></span>
          <span v-if="!health.mysql" class="save-err">MySQL 不可用</span>
        </div>
        <div
          v-if="health?.llm?.last_call"
          class="caption tnum"
          :class="{ 'save-err': health.llm.last_call.reason !== 'ok' }"
        >
          最近一次调用（{{ datetime(health.llm.last_call.ts_ms) }}，{{ health.llm.last_call.model }}）：
          {{
            health.llm.last_call.reason === "ok"
              ? `成功，消耗 ${health.llm.last_call.tokens} tokens`
              : llmReason(health.llm.last_call.reason)
          }}
        </div>
      </div>
    </section>

    <!-- 分组 2：负载预测 -->
    <section v-if="health?.predict" class="settings-group">
      <header class="group-header">
        <h2 class="section-title" style="margin: 0">负载预测（Holt 线性指数平滑）</h2>
        <p class="caption">
          每 5 秒预测各节点 30 秒后的 CPU 忙碌度：≤ 0.7 时系数为 1，0.7 至 1.0 线性降至 0.5 并推送给 Manager（10 秒过期）。开关位于
          <code class="inline-code">config/ai.yaml</code>。
        </p>
      </header>

      <div class="card">
        <dl class="kv">
          <dt>预测服务</dt>
          <dd>{{ health.predict.enabled ? `已开启（${health.predict.nodes} 台节点）` : "已关闭" }}</dd>
          <dt>推送至 Manager</dt>
          <dd>
            {{
              health.predict.push
                ? `已开启（成功 ${health.predict.push_ok} 次，失败 ${health.predict.push_fail} 次）`
                : "已关闭"
            }}
          </dd>
          <dt>最近 1 小时 MAE（Holt）</dt>
          <dd class="mono">{{ num(health.predict.mae_holt, 4) }}</dd>
          <dt>最近 1 小时 MAE（朴素基线）</dt>
          <dd class="mono">{{ num(health.predict.mae_naive, 4) }}</dd>
          <dt>有效对比点数</dt>
          <dd>{{ health.predict.points }}</dd>
        </dl>

        <div
          v-if="health.predict.mae_holt != null && health.predict.mae_naive != null"
          class="predict-verdict"
          :class="health.predict.mae_holt <= health.predict.mae_naive ? 's-normal' : 'sev-medium'"
        >
          <Icon :name="health.predict.mae_holt <= health.predict.mae_naive ? 'status-normal' : 'warn'" :size="15" />
          <span>
            {{
              health.predict.mae_holt <= health.predict.mae_naive
                ? "Holt 预测精度优于朴素基线"
                : "Holt 精度弱于朴素基线，建议在配置中关闭推送（predict.push: false）"
            }}
          </span>
        </div>
      </div>
    </section>

    <!-- 分组 3：日报调度 -->
    <section v-if="health?.report" class="settings-group">
      <header class="group-header">
        <h2 class="section-title" style="margin: 0">运行日报调度</h2>
      </header>

      <div class="card">
        <dl class="kv">
          <dt>自动生成计划</dt>
          <dd>{{ health.report.enabled ? `每天 ${health.report.at} 生成前一日日报` : "已关闭" }}</dd>
          <template v-if="health.report.enabled">
            <dt>下一次运行</dt>
            <dd class="mono">{{ health.report.next_run || "—" }}</dd>
          </template>
          <template v-if="health.report.last">
            <dt>最近生成</dt>
            <dd class="mono">{{ health.report.last.day }}（{{ health.report.last.llm }}）</dd>
          </template>
        </dl>
      </div>
    </section>
  </div>
</template>

<style scoped>
.settings-stack {
  max-width: 720px;
  display: flex;
  flex-direction: column;
  gap: 26px;
}

.settings-group {
  display: flex;
  flex-direction: column;
  gap: 10px;
}

.group-header p {
  margin: 4px 0 0;
  line-height: 1.55;
}

.inline-code {
  font-family: var(--font-mono);
  font-size: 12px;
  padding: 1px 5px;
  border-radius: 5px;
  background: var(--bg-surface-secondary);
}

.inset-list {
  display: flex;
  flex-direction: column;
}

.inset-row {
  display: flex;
  align-items: center;
  gap: 12px;
  padding: 12px 18px;
  border-bottom: 1px solid var(--separator);
  cursor: pointer;
  transition: background-color 0.12s ease;
}

.inset-row:last-child {
  border-bottom: none;
}

.inset-row:hover {
  background: var(--bg-surface-secondary);
}

.inset-row.selected {
  background: var(--accent-soft);
}

.radio-row input[type="radio"] {
  accent-color: var(--accent);
  width: 16px;
  height: 16px;
  margin: 0;
  flex-shrink: 0;
}

.radio-body {
  flex: 1;
  min-width: 0;
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.radio-title {
  font-size: 14px;
  font-weight: 500;
  color: var(--label-primary);
}

.form-rows {
  padding: 14px 18px;
  border-top: 1px solid var(--separator);
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.form-row {
  display: grid;
  grid-template-columns: 88px minmax(0, 1fr);
  align-items: center;
  gap: 12px;
}

.form-label {
  font-size: 13px;
  font-weight: 500;
  color: var(--label-secondary);
}

.key-field {
  display: flex;
  gap: 8px;
  flex-wrap: wrap;
}

.key-field input {
  flex: 1;
  min-width: 200px;
}

.form-footer {
  display: flex;
  align-items: center;
  gap: 12px;
  padding: 12px 18px;
  border-top: 1px solid var(--separator);
  background: var(--bg-surface-secondary);
}

.save-ok {
  font-size: 13px;
  font-weight: 500;
  color: var(--ok-fg);
}

.save-err {
  font-size: 13px;
  font-weight: 500;
  color: var(--bad-fg);
}

.status-card {
  display: flex;
  flex-direction: column;
  gap: 8px;
  padding: 14px 18px;
}

.status-line {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
}

.status-metrics {
  display: flex;
  flex-wrap: wrap;
  gap: 6px 18px;
  font-size: 12.5px;
  color: var(--label-secondary);
}

.status-metrics strong {
  color: var(--label-primary);
}

.predict-verdict {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  margin-top: 14px;
  padding: 8px 12px;
  border-radius: var(--radius-sm);
  font-size: 13px;
  font-weight: 500;
}

@media (max-width: 560px) {
  .form-row {
    grid-template-columns: 1fr;
    gap: 6px;
  }
}
</style>
