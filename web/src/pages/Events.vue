<script setup>
import { computed, onMounted, ref } from "vue";
import { api, addEvent, live } from "../live.js";
import { datetime, KIND_LABEL, eventSummary } from "../fmt.js";
import Icon from "../components/Icon.vue";

const node = ref("");
const kind = ref("");
const loading = ref(false);

// 打开页面时用 REST 补齐最近 200 条（与 WebSocket 推送按 id 去重合并）
onMounted(async () => {
  loading.value = true;
  try {
    for (const e of (await api("/api/events?limit=200")).events) addEvent(e);
  } catch {}
  loading.value = false;
});

const nodeIds = computed(() => [...new Set([...live.nodes.map((n) => n.id), ...live.events.map((e) => e.node)])].sort());
const kinds = computed(() => [...new Set(live.events.map((e) => e.kind))].sort());
const shown = computed(() =>
  live.events.filter((e) => (!node.value || e.node === node.value) && (!kind.value || e.kind === kind.value)),
);
</script>

<template>
  <div class="page-header">
    <div>
      <h1 class="page-title">事件流</h1>
      <p class="page-subtitle">集群状态切换、节点剔除、急救与 AI 诊断实时事件（自动按 Stream ID 去重）</p>
    </div>
  </div>

  <div class="filters">
    <select v-model="node" aria-label="按节点筛选">
      <option value="">全部节点</option>
      <option v-for="n in nodeIds" :key="n" :value="n">{{ n }}</option>
    </select>
    <select v-model="kind" aria-label="按事件种类筛选">
      <option value="">全部种类</option>
      <option v-for="k in kinds" :key="k" :value="k">{{ KIND_LABEL[k] || k }}</option>
    </select>
    <span class="spacer"></span>
    <span class="caption tnum">
      共 {{ shown.length }} 条 · 连接 {{ live.connects }} 次 · 最新 ID
      <span class="mono">{{ live.lastEventId || "—" }}</span>
    </span>
  </div>

  <section class="card card-flush">
    <div v-if="!shown.length" class="empty">
      <Icon name="events" :size="26" style="color: var(--label-tertiary)" />
      <p class="empty-title">{{ loading ? "正在同步事件…" : "暂无匹配的事件" }}</p>
      <p class="empty-desc">
        {{ loading ? "正在从 Manager 拉取最近 200 条历史记录" : "尝试放宽节点或事件种类筛选条件，或等待新事件实时到达。" }}
      </p>
    </div>

    <div v-else class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>时间</th>
            <th>节点</th>
            <th>事件</th>
            <th>详情</th>
            <th>Stream ID</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="e in shown" :key="e.id">
            <td class="num mono">{{ datetime(e.ts) }}</td>
            <td>
              <router-link :to="`/nodes/${encodeURIComponent(e.node)}`" class="link">{{ e.node }}</router-link>
            </td>
            <td>
              <span class="badge" :class="`k-${e.kind}`">{{ KIND_LABEL[e.kind] || e.kind }}</span>
            </td>
            <td>
              <router-link
                v-if="e.kind === 'diagnosis' && e.detail.diag_id"
                :to="`/diagnoses?id=${e.detail.diag_id}&node=${encodeURIComponent(e.node)}`"
                class="link"
              >
                {{ eventSummary(e) }}
              </router-link>
              <template v-else>{{ eventSummary(e) }}</template>
            </td>
            <td class="caption num mono">{{ e.id }}</td>
          </tr>
        </tbody>
      </table>
    </div>
  </section>
</template>
