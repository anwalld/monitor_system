<script setup>
// 日报（M9）：日期列表 + Markdown 正文（LLM 写的或数字表格）+ 按 stats 渲染的数字表格。
import { computed, onMounted, ref } from "vue";
import { Marked } from "marked";
import { api, aiDown } from "../live.js";
import { datetime, llmReason } from "../fmt.js";
import Icon from "../components/Icon.vue";

const list = ref([]);
const day = ref("");
const rep = ref(null);
const err = ref("");
const down = ref(false);
const busy = ref(false);

const ALLOWED_LINK_PROTOCOLS = new Set(["http:", "https:", "mailto:"]);
const ALLOWED_IMG_PROTOCOLS = new Set(["http:", "https:"]);
const ALLOWED_TAGS = new Set([
  "A", "BLOCKQUOTE", "BR", "CODE", "DEL", "EM", "H1", "H2", "H3", "H4", "H5", "H6",
  "HR", "IMG", "LI", "OL", "P", "PRE", "STRONG", "TABLE", "TBODY", "TD", "TH", "THEAD", "TR", "UL",
]);

function isSafeUrl(raw, allowedProtocols) {
  if (!raw || typeof raw !== "string") return false;
  const trimmed = raw.trim();
  if (!trimmed) return false;
  if (trimmed.startsWith("#") || (trimmed.startsWith("/") && !trimmed.startsWith("//"))) return true;
  try {
    const parsed = new URL(trimmed, "https://example.invalid");
    return allowedProtocols.has(parsed.protocol.toLowerCase());
  } catch {
    return false;
  }
}

function sanitizeHtml(dirty) {
  if (typeof DOMParser === "undefined") return "";
  const doc = new DOMParser().parseFromString(dirty, "text/html");
  const cleanNode = (node) => {
    for (const child of Array.from(node.childNodes)) {
      if (child.nodeType === Node.ELEMENT_NODE) {
        const tag = child.tagName.toUpperCase();
        if (!ALLOWED_TAGS.has(tag)) {
          child.remove();
          continue;
        }
        for (const attr of Array.from(child.attributes)) {
          const name = attr.name.toLowerCase();
          if (name.startsWith("on") || name === "style") {
            child.removeAttribute(attr.name);
            continue;
          }
          if (tag === "A" && name === "href") {
            if (!isSafeUrl(attr.value, ALLOWED_LINK_PROTOCOLS)) child.removeAttribute(attr.name);
          } else if (tag === "IMG" && name === "src") {
            if (!isSafeUrl(attr.value, ALLOWED_IMG_PROTOCOLS)) child.removeAttribute(attr.name);
          } else if (!["title", "alt", "rel", "target", "align"].includes(name)) {
            child.removeAttribute(attr.name);
          }
        }
        if (tag === "A" && child.hasAttribute("href")) {
          child.setAttribute("rel", "noopener noreferrer");
        }
        cleanNode(child);
      } else if (child.nodeType !== Node.TEXT_NODE) {
        child.remove();
      }
    }
  };
  cleanNode(doc.body);
  return doc.body.innerHTML;
}

const safeMarked = new Marked({
  renderer: {
    html() {
      return "";
    },
    link({ href, title, tokens }) {
      const text = this.parser.parseInline(tokens);
      if (!isSafeUrl(href, ALLOWED_LINK_PROTOCOLS)) return text;
      const t = title ? ` title="${title.replace(/"/g, "&quot;")}"` : "";
      return `<a href="${href.replace(/"/g, "&quot;")}"${t} rel="noopener noreferrer">${text}</a>`;
    },
    image({ href, title, text }) {
      if (!isSafeUrl(href, ALLOWED_IMG_PROTOCOLS)) return text || "";
      const t = title ? ` title="${title.replace(/"/g, "&quot;")}"` : "";
      const a = (text || "").replace(/"/g, "&quot;");
      return `<img src="${href.replace(/"/g, "&quot;")}" alt="${a}"${t} />`;
    },
  },
});

async function loadList() {
  try {
    list.value = (await api("/api/ai/reports?limit=60")).reports;
    down.value = false;
    err.value = "";
    if (!day.value && list.value.length) open(list.value[0].day);
  } catch (e) {
    down.value = aiDown(e);
    err.value = down.value ? e.message : `加载失败：${e.message}`;
  }
}

async function open(d) {
  day.value = d;
  rep.value = null;
  try {
    rep.value = await api(`/api/ai/reports/${d}`);
    err.value = "";
  } catch (e) {
    err.value = e.status === 404 ? "这一天还没有日报" : `加载失败：${e.message}`;
  }
}

async function regen(d) {
  if (!d) return;
  busy.value = true;
  try {
    rep.value = await api(`/api/ai/reports/${d}`, { method: "POST" });
    day.value = d;
    err.value = "";
    await loadList();
  } catch (e) {
    err.value = `生成失败：${e.message}`;
  }
  busy.value = false;
}

const yesterday = () => {
  const t = new Date(Date.now() - 86400000);
  return `${t.getFullYear()}-${String(t.getMonth() + 1).padStart(2, "0")}-${String(t.getDate()).padStart(2, "0")}`;
};

const pick = ref(yesterday());
const html = computed(() => (rep.value ? sanitizeHtml(safeMarked.parse(rep.value.markdown || "")) : ""));
const st = computed(() => rep.value?.stats || {});
const sourceText = computed(() => {
  const r = st.value.llm;
  if (r === "ok") return `LLM 撰写（${st.value.model}，${st.value.tokens} tokens），正文数字已逐个核对`;
  if (r === "mismatch") return `LLM 正文有数字对不上统计（${(st.value.mismatched || []).join("、")}），仅展示数字表格`;
  return `未使用 LLM（${llmReason(r)}），仅展示数字表格`;
});
const dash = (v) => (v == null ? "—" : v);
onMounted(loadList);
</script>

<template>
  <div class="page-header">
    <div>
      <h1 class="page-title">运行日报</h1>
      <p class="page-subtitle">每日集群可用率、资源峰值、任务吞吐与异常诊断汇总</p>
    </div>
  </div>

  <div v-if="down" class="notice">
    <Icon name="warn" :size="17" />
    <span>AI 服务当前不可用（{{ err }}）。节点调度与其他页面不受影响。</span>
  </div>

  <div v-else class="reports-split">
    <!-- 左侧日期列表 -->
    <aside class="card master-pane" aria-label="日报日期列表">
      <h3 class="section-title">日期归档</h3>
      <div class="gen-row">
        <input v-model="pick" type="date" aria-label="选择日期" />
        <button type="button" class="btn-primary" :disabled="busy" @click="regen(pick)">
          {{ busy ? "生成中…" : "生成" }}
        </button>
      </div>

      <p v-if="!list.length" class="caption" style="margin: 12px 0 4px">
        还没有日报（每天 09:00 自动生成前一天的报告）
      </p>

      <div v-else class="day-list">
        <button
          v-for="r in list"
          :key="r.day"
          type="button"
          class="day-item"
          :class="{ active: r.day === day }"
          @click="open(r.day)"
        >
          <span class="mono">{{ r.day }}</span>
          <span
            class="day-tag"
            :class="r.llm === 'ok' ? 'tag-llm' : r.llm === 'mismatch' ? 'tag-warn' : 'tag-plain'"
          >
            {{ r.llm === "ok" ? "LLM" : r.llm === "mismatch" ? "核对未过" : "表格" }}
          </span>
        </button>
      </div>
    </aside>

    <!-- 右侧日报正文与统计 -->
    <section class="card reader-pane">
      <div v-if="err" class="notice notice-error" style="margin-bottom: 14px">
        <Icon name="warn" :size="16" />
        <span>{{ err }}</span>
      </div>

      <div v-if="!rep && !err" class="empty">
        <Icon name="reports" :size="26" style="color: var(--label-tertiary)" />
        <p class="empty-title">选择日期查看运行日报</p>
        <p class="empty-desc">可在左侧选择已有归档日期，或指定日期手动生成一份新的运行日报。</p>
      </div>

      <template v-if="rep">
        <div class="reader-bar">
          <div class="reader-meta">
            <h2 class="reader-day mono">{{ rep.day }}</h2>
            <p class="caption">{{ sourceText }} · 生成于 {{ datetime(rep.created_at) }}</p>
          </div>
          <button type="button" :disabled="busy" @click="regen(rep.day)">
            <Icon name="refresh" :size="14" />
            <span>{{ busy ? "生成中…" : "重新生成" }}</span>
          </button>
        </div>

        <article class="prose" v-html="html"></article>

        <div class="stats-block">
          <h3 class="section-title">原始统计数据（MySQL 核算）</h3>
          <div class="table-wrap stats-table-wrap">
            <table>
              <thead>
                <tr>
                  <th>节点</th>
                  <th>可用率</th>
                  <th>CPU 平均 / 最大</th>
                  <th>剔除</th>
                  <th>急救</th>
                  <th>任务</th>
                  <th>超时</th>
                  <th>P50 / P99 / 最大 (ms)</th>
                </tr>
              </thead>
              <tbody>
                <tr v-for="n in st.nodes" :key="n.node">
                  <td style="font-weight: 500">{{ n.node }}</td>
                  <td class="num">{{ n.avail_pct }}%（{{ n.avail_h }} h）</td>
                  <td class="num">{{ dash(n.cpu_avg_pct) }}% / {{ dash(n.cpu_max_pct) }}%</td>
                  <td class="num">{{ n.evictions }}</td>
                  <td class="num">{{ n.rescues }}</td>
                  <td class="num">{{ n.tasks }}</td>
                  <td class="num">
                    {{ n.timeouts }}
                    <span v-if="n.unconfirmed" class="caption">（确认超时 {{ n.unconfirmed }}）</span>
                  </td>
                  <td class="num">{{ dash(n.p50_ms) }} / {{ dash(n.p99_ms) }} / {{ dash(n.max_ms) }}</td>
                </tr>
                <tr v-if="st.totals" class="total-row">
                  <td>合计</td>
                  <td></td>
                  <td></td>
                  <td class="num">{{ st.totals.evictions }}</td>
                  <td class="num">{{ st.totals.rescues }}</td>
                  <td class="num">{{ st.totals.tasks }}</td>
                  <td class="num">
                    {{ st.totals.timeouts }}
                    <span v-if="st.totals.unconfirmed" class="caption">（确认超时 {{ st.totals.unconfirmed }}）</span>
                  </td>
                  <td class="num">{{ dash(st.totals.p50_ms) }} / {{ dash(st.totals.p99_ms) }} / {{ dash(st.totals.max_ms) }}</td>
                </tr>
              </tbody>
            </table>
          </div>

          <p class="caption footnote">
            AI 诊断 {{ st.diagnoses?.total || 0 }} 条（高 {{ st.diagnoses?.high || 0 }}、中
            {{ st.diagnoses?.medium || 0 }}、低 {{ st.diagnoses?.low || 0 }}）。可用率 = 当天收到的每秒样本数 /
            当天秒数；完成时间仅统计 done 任务；超时含执行超时与确认超时。
          </p>
        </div>
      </template>
    </section>
  </div>
</template>

<style scoped>
.reports-split {
  display: grid;
  grid-template-columns: 272px minmax(0, 1fr);
  gap: 18px;
  align-items: start;
}

.master-pane {
  padding: 16px;
}

.gen-row {
  display: flex;
  gap: 8px;
  margin-bottom: 12px;
}

.gen-row input {
  flex: 1;
  min-width: 0;
}

.day-list {
  display: flex;
  flex-direction: column;
  gap: 3px;
  max-height: 520px;
  overflow-y: auto;
}

.day-item {
  width: 100%;
  justify-content: space-between;
  background: transparent;
  border-color: transparent;
  box-shadow: none;
  padding: 7px 10px;
  border-radius: var(--radius-sm);
  color: var(--label-secondary);
}

.day-item:hover {
  background: var(--bg-surface-secondary);
  color: var(--label-primary);
}

.day-item.active {
  background: var(--accent-soft);
  color: var(--accent);
  font-weight: 600;
}

.day-tag {
  font-size: 11px;
  font-weight: 600;
  padding: 1px 7px;
  border-radius: var(--radius-pill);
}

.tag-llm {
  background: var(--info-bg);
  color: var(--info-fg);
}

.tag-warn {
  background: var(--warn-bg);
  color: var(--warn-fg);
}

.tag-plain {
  background: var(--bg-surface-secondary);
  color: var(--label-tertiary);
}

.reader-pane {
  min-width: 0;
  padding: 22px 24px;
}

.reader-bar {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
  padding-bottom: 16px;
  border-bottom: 1px solid var(--separator);
  margin-bottom: 18px;
}

.reader-day {
  margin: 0 0 4px;
  font-size: 20px;
  font-weight: 700;
}

.reader-meta p {
  margin: 0;
}

.prose {
  max-width: 72ch;
  line-height: 1.75;
  color: var(--label-primary);
}

.prose :deep(h1),
.prose :deep(h2),
.prose :deep(h3) {
  margin: 20px 0 8px;
  letter-spacing: -0.015em;
}

.prose :deep(p) {
  margin: 8px 0;
}

.prose :deep(blockquote) {
  margin: 10px 0;
  padding: 8px 14px;
  border-left: 3px solid var(--warn-dot);
  background: var(--bg-surface-secondary);
  border-radius: 0 var(--radius-sm) var(--radius-sm) 0;
  color: var(--label-secondary);
}

.prose :deep(table) {
  margin: 12px 0;
  border: 0.5px solid var(--separator);
  border-radius: var(--radius-sm);
  overflow: hidden;
}

.stats-block {
  margin-top: 26px;
  padding-top: 20px;
  border-top: 1px solid var(--separator);
}

.stats-table-wrap {
  border: 0.5px solid var(--separator);
  border-radius: var(--radius-md);
}

.total-row td {
  font-weight: 600;
  background: var(--bg-surface-secondary);
}

.footnote {
  margin: 12px 0 0;
  line-height: 1.6;
}

@media (max-width: 860px) {
  .reports-split {
    grid-template-columns: 1fr;
  }
}
</style>
