<script setup>
// 运维问答（M9）：POST /api/ai/chat，SSE 流式显示回答和工具调用。EventSource 不支持 POST，用 fetch + ReadableStream 解析。
import { nextTick, ref } from "vue";
import { live } from "../live.js";
import { llmReason } from "../fmt.js";
import Icon from "../components/Icon.vue";

const msgs = ref([]); // { role, content, tools: [{id,name,args,ok,ms,summary}], done, error }
const input = ref("");
const busy = ref(false);
const listEl = ref(null);
const examples = [
  "现在哪台节点最闲？",
  "lm-worker-1 为什么分数低？",
  "最近 1 小时任务完成时间 P99 是多少？",
  "最近 24 小时有哪些 AI 诊断？",
];
let controller = null;

const TOOL_LABEL = {
  list_nodes: "列出节点",
  get_node_metrics: "查询指标",
  get_node_events: "查询事件",
  explain_score: "解释分数",
  get_task_stats: "任务统计",
  get_diagnoses: "查询诊断",
};

async function scroll() {
  await nextTick();
  listEl.value?.scrollTo({ top: listEl.value.scrollHeight, behavior: "smooth" });
}

function history() {
  // 最近 10 轮：只发文本，不发工具细节
  return msgs.value
    .filter((m) => m.content && !m.error)
    .slice(-20)
    .map((m) => ({ role: m.role, content: m.content }));
}

async function send(text) {
  const q = (text ?? input.value).trim();
  if (!q || busy.value) return;
  input.value = "";
  msgs.value.push({ role: "user", content: q });
  const reply = { role: "assistant", content: "", pre: "", tools: [], done: null, error: "" };
  msgs.value.push(reply);
  const r = msgs.value[msgs.value.length - 1]; // 响应式代理
  busy.value = true;
  scroll();
  controller = new AbortController();
  try {
    const headers = { "Content-Type": "application/json" };
    if (live.token) headers.Authorization = `Bearer ${live.token}`;
    const resp = await fetch("/api/ai/chat", {
      method: "POST",
      headers,
      body: JSON.stringify({ messages: history() }),
      signal: controller.signal,
    });
    if (resp.status === 401) {
      live.status = "unauthorized";
      throw new Error("token 无效");
    }
    if (!resp.ok) {
      let detail = "";
      try {
        detail = (await resp.json()).detail || "";
      } catch {}
      throw Object.assign(new Error(detail || `HTTP ${resp.status}`), { status: resp.status });
    }
    const reader = resp.body.getReader();
    const dec = new TextDecoder();
    let buf = "";
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buf += dec.decode(value, { stream: true });
      let i;
      while ((i = buf.indexOf("\n\n")) >= 0) {
        const block = buf.slice(0, i);
        buf = buf.slice(i + 2);
        let ev = "message",
          data = "";
        for (const line of block.split("\n")) {
          if (line.startsWith("event: ")) ev = line.slice(7);
          else if (line.startsWith("data: ")) data += line.slice(6);
        }
        if (!data) continue;
        const d = JSON.parse(data);
        if (ev === "delta") r.content += d.text;
        else if (ev === "tool_call") {
          // 模型调工具前说的话（“我先查一下……”）不算回答正文，单独放
          if (r.content.trim()) r.pre += (r.pre ? " " : "") + r.content.trim();
          r.content = "";
          r.tools.push({ id: d.id, name: d.name, args: d.args, pending: true });
        } else if (ev === "tool_result") {
          const t = r.tools.find((x) => x.id === d.id && x.pending);
          if (t) Object.assign(t, { pending: false, ok: d.ok, ms: d.ms, summary: d.summary });
        } else if (ev === "done") r.done = d;
        else if (ev === "error") r.error = d.reason;
        scroll();
      }
    }
  } catch (e) {
    if (e.name !== "AbortError") {
      r.error = [0, 502, 503, 504].includes(e.status) || e instanceof TypeError ? "AI 服务不可用" : e.message;
    }
  }
  busy.value = false;
  controller = null;
  scroll();
}

function stop() {
  controller?.abort();
}
function clear() {
  if (!busy.value) msgs.value = [];
}
const errText = (r) =>
  r === "disabled" || r === "no_key" || r === "unknown_vendor" || r === "unknown_model"
    ? `${llmReason(r)}：请前往“设置”选择厂商和模型并填写 API Key`
    : llmReason(r);
const argText = (a) => (a && typeof a === "object" ? Object.entries(a).map(([k, v]) => `${k}=${v}`).join(", ") : a || "");
</script>

<template>
  <div class="page-header">
    <div>
      <h1 class="page-title">运维问答</h1>
      <p class="page-subtitle">使用自然语言查询节点状态、评分、事件、任务与诊断 · 只读模式，不会执行任何操作</p>
    </div>
    <button
      v-if="msgs.length"
      type="button"
      class="btn-destructive"
      :disabled="busy"
      @click="clear"
    >
      清空对话
    </button>
  </div>

  <div class="chat-shell card card-flush">
    <div ref="listEl" class="msgs">
      <div v-if="!msgs.length" class="welcome">
        <div class="welcome-icon" aria-hidden="true">
          <Icon name="sparkles" :size="22" />
        </div>
        <h2 class="welcome-title">有什么想了解的集群状况？</h2>
        <p class="welcome-desc">助手仅具备只读工具权限，可实时检索节点指标、调度评分与历史诊断。</p>
        <div class="chips">
          <button v-for="e in examples" :key="e" type="button" class="chip" @click="send(e)">
            {{ e }}
          </button>
        </div>
      </div>

      <div v-for="(m, i) in msgs" :key="i" class="msg" :class="m.role">
        <template v-if="m.role === 'user'">
          <div class="bubble user-bubble">{{ m.content }}</div>
        </template>
        <template v-else>
          <div v-if="m.pre" class="pre caption">{{ m.pre }}</div>
          <details v-if="m.tools.length" class="tools" :open="busy && i === msgs.length - 1">
            <summary class="tools-summary">
              <Icon name="sparkles" :size="13" />
              <span>已调用 {{ m.tools.length }} 个只读工具</span>
            </summary>
            <div class="tool-list">
              <div v-for="t in m.tools" :key="t.id" class="tool-item">
                <span class="tool-state" :class="t.pending ? 'pending' : t.ok ? 'ok' : 'bad'">
                  {{ t.pending ? "…" : t.ok ? "✓" : "✗" }}
                </span>
                <span class="tool-name">{{ TOOL_LABEL[t.name] || t.name }}</span>
                <code class="tool-call mono">{{ t.name }}({{ argText(t.args) }})</code>
                <span v-if="!t.pending" class="caption tnum">→ {{ t.summary }} ({{ t.ms }} ms)</span>
              </div>
            </div>
          </details>
          <div v-if="m.content || (busy && i === msgs.length - 1 && !m.error)" class="bubble answer-bubble">
            {{ m.content }}<span v-if="busy && i === msgs.length - 1 && !m.error" class="cursor" aria-hidden="true"></span>
          </div>
          <div v-if="m.error" class="notice notice-error" style="max-width: 88%">
            <Icon name="warn" :size="16" />
            <span>{{ errText(m.error) }}</span>
          </div>
          <div v-if="m.done" class="caption tnum done-meta">
            <span class="mono">{{ m.done.model }}</span> · {{ m.done.tokens }} tokens · {{ (m.done.ms / 1000).toFixed(1) }} 秒
          </div>
        </template>
      </div>
    </div>

    <form class="composer" @submit.prevent="send()">
      <input
        v-model="input"
        type="text"
        class="composer-input"
        placeholder="例如：lm-worker-1 最近 1 小时被剔除过吗？"
        aria-label="输入运维问题"
        :disabled="busy"
      />
      <button v-if="busy" type="button" class="btn-destructive composer-btn" aria-label="停止生成" @click="stop">
        <Icon name="stop" :size="14" />
        <span>停止</span>
      </button>
      <button v-else type="submit" class="btn-primary composer-btn" :disabled="!input.trim()" aria-label="发送问题">
        <Icon name="send" :size="15" />
        <span>发送</span>
      </button>
    </form>
  </div>
</template>

<style scoped>
.chat-shell {
  display: flex;
  flex-direction: column;
  height: calc(100vh - 188px);
  min-height: 460px;
}

.msgs {
  flex: 1;
  overflow-y: auto;
  padding: 20px 22px;
  display: flex;
  flex-direction: column;
  gap: 14px;
}

.welcome {
  margin: auto;
  max-width: 560px;
  text-align: center;
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 10px;
  padding: 24px 12px;
}

.welcome-icon {
  width: 44px;
  height: 44px;
  border-radius: 12px;
  background: var(--accent-soft);
  color: var(--accent);
  display: inline-flex;
  align-items: center;
  justify-content: center;
}

.welcome-title {
  margin: 4px 0 0;
  font-size: 18px;
  font-weight: 600;
  letter-spacing: -0.015em;
}

.welcome-desc {
  margin: 0;
  font-size: 13.5px;
  color: var(--label-secondary);
}

.chips {
  display: flex;
  flex-wrap: wrap;
  justify-content: center;
  gap: 8px;
  margin-top: 8px;
}

.chip {
  border-radius: var(--radius-pill);
  font-size: 12.5px;
  padding: 6px 13px;
  background: var(--bg-surface-secondary);
  border-color: var(--separator);
  box-shadow: none;
}

.chip:hover {
  background: var(--accent-soft);
  color: var(--accent);
  border-color: transparent;
}

.msg {
  display: flex;
  flex-direction: column;
  gap: 6px;
}

.msg.user {
  align-items: flex-end;
}

.msg.assistant {
  align-items: flex-start;
}

.bubble {
  max-width: min(760px, 88%);
  padding: 10px 14px;
  border-radius: 16px;
  white-space: pre-wrap;
  line-height: 1.6;
  font-size: 14px;
}

.user-bubble {
  background: #0071e3;
  color: #ffffff;
  border-bottom-right-radius: 5px;
}

.answer-bubble {
  background: var(--bg-surface-secondary);
  color: var(--label-primary);
  border-bottom-left-radius: 5px;
}

.pre {
  font-style: italic;
  padding-left: 2px;
}

.tools {
  max-width: min(760px, 90%);
  background: var(--bg-surface-secondary);
  border: 0.5px solid var(--separator);
  border-radius: var(--radius-md);
  padding: 6px 12px;
  font-size: 12.5px;
}

.tools-summary {
  display: flex;
  align-items: center;
  gap: 6px;
  cursor: pointer;
  color: var(--label-secondary);
  font-weight: 500;
  list-style: none;
}

.tools-summary::-webkit-details-marker {
  display: none;
}

.tool-list {
  display: flex;
  flex-direction: column;
  gap: 5px;
  margin-top: 8px;
  padding-top: 8px;
  border-top: 1px solid var(--separator);
}

.tool-item {
  display: flex;
  align-items: baseline;
  gap: 6px;
  flex-wrap: wrap;
}

.tool-state {
  font-weight: 700;
  width: 14px;
  text-align: center;
}
.tool-state.ok { color: var(--ok-fg); }
.tool-state.bad { color: var(--bad-fg); }
.tool-state.pending { color: var(--label-tertiary); }

.tool-name {
  font-weight: 500;
  color: var(--label-primary);
}

.tool-call {
  font-size: 11.5px;
  color: var(--label-secondary);
  word-break: break-all;
}

.done-meta {
  padding-left: 4px;
}

.cursor {
  display: inline-block;
  width: 7px;
  height: 14px;
  margin-left: 3px;
  vertical-align: -2px;
  border-radius: 2px;
  background: var(--accent);
  animation: blink 1s step-end infinite;
}

@keyframes blink {
  50% { opacity: 0; }
}

.composer {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 12px 14px;
  border-top: 1px solid var(--separator);
  background: var(--bg-surface);
}

.composer-input {
  flex: 1;
  min-width: 0;
  min-height: 36px;
  border-radius: var(--radius-pill);
  padding: 6px 14px;
}

.composer-btn {
  border-radius: var(--radius-pill);
  min-height: 36px;
  padding: 6px 14px;
}
</style>
