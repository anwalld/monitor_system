<script setup>
// 一条诊断的详情：可能原因、建议操作、触发异常、上下文（按需加载）
import { onMounted, ref } from "vue";
import { api } from "../live.js";
import { num, llmReason } from "../fmt.js";
import Icon from "./Icon.vue";

const props = defineProps({ id: Number });
const d = ref(null);
const err = ref("");
const showCtx = ref(false);

onMounted(async () => {
  try {
    d.value = await api(`/api/ai/diagnoses/${props.id}`);
  } catch (e) {
    err.value = `加载失败：${e.message}`;
  }
});
</script>

<template>
  <div class="diag-detail">
    <div v-if="err" class="notice notice-error">
      <Icon name="warn" :size="16" />
      <span>{{ err }}</span>
    </div>
    <div v-else-if="!d" class="diag-loading">正在加载诊断详情…</div>
    <template v-else>
      <div class="diag-meta tnum">
        <span class="meta-pill">{{ llmReason(d.report.llm) }}</span>
        <span v-if="d.model" class="mono">{{ d.model }}</span>
        <span v-if="d.tokens">{{ d.tokens }} tokens</span>
        <span v-if="d.report.attempts">请求 {{ d.report.attempts }} 次</span>
      </div>

      <div class="diag-grid">
        <section class="diag-section">
          <h4 class="diag-heading">可能原因</h4>
          <p v-if="!d.report.causes.length" class="muted">
            未使用 LLM 分析，仅展示统计结果：{{ d.report.summary }}
          </p>
          <ol v-else class="cause-list">
            <li v-for="(c, i) in d.report.causes" :key="i" class="cause-item">
              <div class="cause-head">
                <span class="cause-text">{{ c.cause }}</span>
                <span class="conf-badge tnum">置信度 {{ Math.round((c.confidence || 0) * 100) }}%</span>
              </div>
              <div class="conf-bar" aria-hidden="true">
                <i :style="{ width: `${Math.min(100, Math.max(0, (c.confidence || 0) * 100))}%` }"></i>
              </div>
              <ul v-if="c.evidence?.length" class="evidence-list">
                <li v-for="(e, j) in c.evidence" :key="j">{{ e }}</li>
              </ul>
            </li>
          </ol>
        </section>

        <section v-if="d.report.actions.length" class="diag-section">
          <h4 class="diag-heading">
            建议操作
            <span class="advisory-tag">仅建议，不自动执行</span>
          </h4>
          <ul class="action-list">
            <li v-for="(a, i) in d.report.actions" :key="i">{{ a }}</li>
          </ul>
        </section>
      </div>

      <section class="diag-trigger">
        <div class="trigger-row">
          <span class="eyebrow">触发异常</span>
          <span class="trigger-main tnum">
            <strong>{{ d.anomaly.trigger.label }}</strong>
            · 规则 <code class="inline-code">{{ d.anomaly.trigger.rule }}</code>
            <template v-if="d.anomaly.trigger.z != null">
              · 当前 {{ num(d.anomaly.trigger.value, 4) }} · 中位数 {{ num(d.anomaly.trigger.median, 4) }} · z={{ num(d.anomaly.trigger.z, 1) }}
            </template>
            <template v-else-if="d.anomaly.trigger.value != null">
              · 10 秒平均 {{ num(d.anomaly.trigger.value, 4) }}
            </template>
          </span>
        </div>
        <div v-if="d.anomaly.related.length" class="caption">
          同时出现：{{ d.anomaly.related.map((r) => r.label).join("、") }}
        </div>
      </section>

      <div class="ctx-wrap">
        <button
          type="button"
          class="btn-ghost ctx-toggle"
          :aria-expanded="showCtx"
          @click="showCtx = !showCtx"
        >
          <span class="chevron" :class="{ open: showCtx }">
            <Icon name="chevron-right" :size="14" />
          </span>
          {{ showCtx ? "收起发给模型的上下文" : "查看发给模型的上下文" }}
        </button>
        <pre v-if="showCtx" class="ctx-pre mono">{{ JSON.stringify(d.anomaly.context, null, 2) }}</pre>
      </div>
    </template>
  </div>
</template>

<style scoped>
.diag-detail {
  background: var(--bg-surface-secondary);
  border-radius: var(--radius-md);
  padding: 14px 16px;
  display: flex;
  flex-direction: column;
  gap: 14px;
}

.diag-loading {
  font-size: 13px;
  color: var(--label-secondary);
  padding: 6px 0;
}

.diag-meta {
  display: flex;
  align-items: center;
  gap: 10px;
  flex-wrap: wrap;
  font-size: 12px;
  color: var(--label-secondary);
}

.meta-pill {
  padding: 2px 8px;
  border-radius: var(--radius-pill);
  background: var(--bg-surface);
  color: var(--label-primary);
  font-weight: 600;
  border: 0.5px solid var(--separator);
}

.diag-grid {
  display: grid;
  grid-template-columns: repeat(auto-fit, minmax(280px, 1fr));
  gap: 16px;
}

.diag-section {
  background: var(--bg-surface);
  border-radius: var(--radius-sm);
  padding: 12px 14px;
  border: 0.5px solid var(--separator);
}

.diag-heading {
  margin: 0 0 10px;
  font-size: 13px;
  font-weight: 600;
  color: var(--label-primary);
  display: flex;
  align-items: center;
  gap: 8px;
}

.advisory-tag {
  font-size: 11px;
  font-weight: 500;
  color: var(--label-tertiary);
  padding: 1px 7px;
  border-radius: var(--radius-pill);
  background: var(--bg-surface-secondary);
}

.cause-list {
  margin: 0;
  padding-left: 18px;
  display: flex;
  flex-direction: column;
  gap: 12px;
}

.cause-head {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 10px;
}

.cause-text {
  font-weight: 500;
  color: var(--label-primary);
}

.conf-badge {
  font-size: 11.5px;
  font-weight: 600;
  color: var(--accent);
  white-space: nowrap;
}

.conf-bar {
  height: 4px;
  background: var(--bg-surface-secondary);
  border-radius: 2px;
  overflow: hidden;
  margin: 6px 0 6px;
}

.conf-bar > i {
  display: block;
  height: 100%;
  background: var(--accent);
  border-radius: 2px;
}

.evidence-list {
  margin: 4px 0 0;
  padding-left: 16px;
  font-size: 12.5px;
  color: var(--label-secondary);
  display: flex;
  flex-direction: column;
  gap: 3px;
}

.action-list {
  margin: 0;
  padding-left: 18px;
  font-size: 13px;
  color: var(--label-primary);
  display: flex;
  flex-direction: column;
  gap: 6px;
}

.diag-trigger {
  display: flex;
  flex-direction: column;
  gap: 4px;
  padding-top: 4px;
  border-top: 1px solid var(--separator);
}

.trigger-row {
  display: flex;
  align-items: baseline;
  gap: 10px;
  flex-wrap: wrap;
}

.trigger-main {
  font-size: 13px;
  color: var(--label-primary);
}

.inline-code {
  font-family: var(--font-mono);
  font-size: 12px;
  padding: 1px 5px;
  border-radius: 5px;
  background: var(--bg-surface);
  border: 0.5px solid var(--separator);
}

.ctx-wrap {
  display: flex;
  flex-direction: column;
  align-items: flex-start;
  gap: 8px;
}

.ctx-toggle {
  font-size: 12.5px;
  padding: 4px 8px;
}

.ctx-pre {
  width: 100%;
  margin: 0;
  padding: 12px;
  background: var(--bg-surface);
  border: 0.5px solid var(--separator);
  border-radius: var(--radius-sm);
  font-size: 11.5px;
  line-height: 1.55;
  white-space: pre-wrap;
  word-break: break-word;
  max-height: 320px;
  overflow: auto;
  color: var(--label-secondary);
}
</style>
