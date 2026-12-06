<script setup>
import { computed, onBeforeUnmount, onMounted, ref, watch } from "vue";
import { useRoute } from "vue-router";
import DiagDetail from "../components/DiagDetail.vue";
import Icon from "../components/Icon.vue";
import { api, aiDown, live, onEvent } from "../live.js";
import { datetime, SEV_LABEL, llmReason } from "../fmt.js";

const route = useRoute();
const node = ref(route.query.node || "");
const severity = ref("");
const hours = ref(24);
const rows = ref([]);
const open = ref(Number(route.query.id) || null);
const err = ref("");
const down = ref(false);
const loading = ref(false);

const timeRanges = [
  { value: 1, label: "1 小时" },
  { value: 24, label: "24 小时" },
  { value: 168, label: "7 天" },
];

async function load() {
  loading.value = true;
  const q = new URLSearchParams({ hours: hours.value, limit: 500 });
  if (node.value) q.set("node", node.value);
  if (severity.value) q.set("severity", severity.value);
  try {
    rows.value = (await api(`/api/ai/diagnoses?${q}`)).diagnoses;
    err.value = "";
    down.value = false;
  } catch (e) {
    down.value = aiDown(e);
    err.value = e.message;
  }
  loading.value = false;
}

let off = null;
let timer = null;
onMounted(() => {
  load();
  // 诊断事件实时到达：重新拉列表（事件里只有摘要，列表需要完整的一行）
  off = onEvent((e) => {
    if (e.kind === "diagnosis") {
      clearTimeout(timer);
      timer = setTimeout(load, 300);
    }
  });
});
onBeforeUnmount(() => {
  off?.();
  clearTimeout(timer);
});
watch([node, severity, hours], load);

const nodeIds = computed(() => [...new Set([...live.nodes.map((n) => n.id), ...rows.value.map((r) => r.node)])].sort());
const toggle = (id) => (open.value = open.value === id ? null : id);
</script>

<template>
  <div class="page-header">
    <div>
      <h1 class="page-title">AI 诊断</h1>
      <p class="page-subtitle">异常检测与根因分析记录 · 诊断仅提供操作建议，不会自动执行</p>
    </div>
  </div>

  <div class="filters">
    <div class="segmented" role="group" aria-label="时间范围">
      <button
        v-for="r in timeRanges"
        :key="r.value"
        type="button"
        :class="{ active: hours === r.value }"
        :aria-pressed="hours === r.value"
        @click="hours = r.value"
      >
        {{ r.label }}
      </button>
    </div>

    <select v-model="node" aria-label="按节点筛选">
      <option value="">全部节点</option>
      <option v-for="n in nodeIds" :key="n" :value="n">{{ n }}</option>
    </select>

    <select v-model="severity" aria-label="按严重度筛选">
      <option value="">全部严重度</option>
      <option value="high">高严重度</option>
      <option value="medium">中严重度</option>
      <option value="low">低严重度</option>
    </select>

    <span class="spacer"></span>
    <span class="caption tnum">共 {{ rows.length }} 条</span>
  </div>

  <div v-if="down" class="notice">
    <Icon name="warn" :size="17" />
    <span>AI 服务当前不可用（{{ err }}）。节点调度、遥测曲线与其他页面不受影响。</span>
  </div>

  <section v-else class="card card-flush">
    <div v-if="err" style="padding: 14px 16px">
      <div class="notice notice-error">
        <Icon name="warn" :size="16" />
        <span>加载失败：{{ err }}</span>
      </div>
    </div>

    <div v-if="!rows.length" class="empty">
      <Icon name="diagnoses" :size="26" style="color: var(--label-tertiary)" />
      <p class="empty-title">{{ loading ? "正在加载诊断记录…" : "暂无诊断记录" }}</p>
      <p class="empty-desc">
        {{ loading ? "正在查询所选时间窗口内的异常诊断" : "当前筛选条件下未发现异常诊断，集群运行平稳。" }}
      </p>
    </div>

    <div v-else class="table-wrap">
      <table>
        <thead>
          <tr>
            <th style="width: 32px"></th>
            <th>时间</th>
            <th>节点</th>
            <th>严重度</th>
            <th>结论</th>
            <th>触发</th>
            <th>来源</th>
          </tr>
        </thead>
        <tbody>
          <template v-for="r in rows" :key="r.id">
            <tr
              class="click"
              tabindex="0"
              role="button"
              :aria-expanded="open === r.id"
              @click="toggle(r.id)"
              @keydown.enter.prevent="toggle(r.id)"
              @keydown.space.prevent="toggle(r.id)"
            >
              <td>
                <span class="chevron" :class="{ open: open === r.id }">
                  <Icon name="chevron-right" :size="14" />
                </span>
              </td>
              <td class="num mono">{{ datetime(r.ts) }}</td>
              <td>
                <router-link :to="`/nodes/${encodeURIComponent(r.node)}`" class="link" @click.stop>
                  {{ r.node }}
                </router-link>
              </td>
              <td>
                <span class="badge" :class="`sev-${r.severity}`">{{ SEV_LABEL[r.severity] || r.severity }}</span>
              </td>
              <td>{{ r.summary }}</td>
              <td class="muted">{{ r.label || r.metric }}</td>
              <td class="caption mono">{{ r.model || llmReason(r.llm) }}</td>
            </tr>
            <tr v-if="open === r.id" class="detail-row">
              <td colspan="7"><DiagDetail :id="r.id" /></td>
            </tr>
          </template>
        </tbody>
      </table>
    </div>
  </section>
</template>
