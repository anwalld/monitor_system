<script setup>
import { ref, computed, onMounted, onBeforeUnmount, watch } from "vue";
import { useRoute } from "vue-router";
import { live, setToken, reconnectNow } from "./live.js";
import Icon from "./components/Icon.vue";

const route = useRoute();
const tokenInput = ref(live.token);
const sidebarCollapsed = ref(false);
const mobileDrawerOpen = ref(false);

const navGroups = [
  {
    label: "监控",
    items: [
      { to: "/", label: "总览", icon: "overview", exact: true },
      { to: "/events", label: "事件", icon: "events" },
      { to: "/diagnoses", label: "诊断", icon: "diagnoses" },
    ],
  },
  {
    label: "智能与配置",
    items: [
      { to: "/chat", label: "运维问答", icon: "chat" },
      { to: "/reports", label: "运行日报", icon: "reports" },
      { to: "/settings", label: "设置", icon: "settings" },
    ],
  },
];

const routeTitle = computed(() => {
  if (route.path === "/") return "集群总览";
  if (route.path.startsWith("/nodes/")) return `节点 · ${route.params.id}`;
  if (route.path === "/events") return "事件流";
  if (route.path === "/diagnoses") return "AI 诊断";
  if (route.path === "/chat") return "运维问答";
  if (route.path === "/reports") return "运行日报";
  if (route.path === "/settings") return "系统设置";
  return "节点监控看板";
});

const onlineCount = computed(() => live.nodes.filter((n) => n.online).length);

const statusText = computed(
  () =>
    ({
      open: "实时已连接",
      connecting: "连接中…",
      closed: `已断开 · ${live.retryIn}s 后重连`,
      unauthorized: "Token 无效",
    })[live.status],
);

const statusClass = computed(
  () =>
    ({
      open: "conn-ok",
      connecting: "conn-warn",
      closed: "conn-bad",
      unauthorized: "conn-bad",
    })[live.status],
);

// macOS 标准快捷键 Cmd/Ctrl + \ 切换侧边栏
function onKeydown(e) {
  if ((e.metaKey || e.ctrlKey) && e.key === "\\") {
    e.preventDefault();
    sidebarCollapsed.value = !sidebarCollapsed.value;
  } else if (e.key === "Escape" && mobileDrawerOpen.value) {
    mobileDrawerOpen.value = false;
  }
}

watch(
  () => route.fullPath,
  () => {
    mobileDrawerOpen.value = false;
  },
);

onMounted(() => window.addEventListener("keydown", onKeydown));
onBeforeUnmount(() => window.removeEventListener("keydown", onKeydown));
</script>

<template>
  <div class="app-shell" :class="{ 'sidebar-collapsed': sidebarCollapsed }">
    <!-- 移动端抽屉遮罩 -->
    <div
      v-if="mobileDrawerOpen"
      class="drawer-backdrop"
      aria-hidden="true"
      @click="mobileDrawerOpen = false"
    ></div>

    <!-- 侧边栏（Functional Layer：Liquid Glass） -->
    <aside
      class="sidebar"
      :class="{ 'mobile-open': mobileDrawerOpen }"
      aria-label="主导航"
    >
      <div class="sidebar-brand">
        <span class="brand-mark" aria-hidden="true">
          <Icon name="server" :size="15" />
        </span>
        <div class="brand-text">
          <span class="brand-name">节点监控看板</span>
          <span class="brand-sub">Cluster Telemetry</span>
        </div>
        <button
          type="button"
          class="btn-ghost mobile-close"
          aria-label="关闭导航"
          @click="mobileDrawerOpen = false"
        >
          <Icon name="close" :size="16" />
        </button>
      </div>

      <nav class="sidebar-nav">
        <div v-for="group in navGroups" :key="group.label" class="nav-group">
          <div class="nav-group-label">{{ group.label }}</div>
          <router-link
            v-for="item in group.items"
            :key="item.to"
            :to="item.to"
            class="nav-item"
            :class="{
              active: item.exact
                ? route.path === '/' || route.path.startsWith('/nodes/')
                : route.path.startsWith(item.to),
            }"
          >
            <Icon :name="item.icon" :size="16" class="nav-ico" />
            <span class="nav-label">{{ item.label }}</span>
            <span
              v-if="item.to === '/' && live.nodes.length"
              class="nav-count tnum"
              :title="`在线 ${onlineCount} / 总计 ${live.nodes.length}`"
            >
              {{ onlineCount }}/{{ live.nodes.length }}
            </span>
          </router-link>
        </div>
      </nav>
    </aside>

    <!-- 右侧主工作区 -->
    <div class="workspace">
      <!-- 顶部工具栏（Functional Layer：Liquid Glass） -->
      <header class="toolbar">
        <div class="toolbar-leading">
          <button
            type="button"
            class="btn-ghost desktop-sidebar-btn"
            :aria-label="sidebarCollapsed ? '显示侧边栏' : '隐藏侧边栏'"
            :title="sidebarCollapsed ? '显示侧边栏 (⌘\\)' : '隐藏侧边栏 (⌘\\)'"
            @click="sidebarCollapsed = !sidebarCollapsed"
          >
            <Icon name="sidebar" :size="17" />
          </button>
          <button
            type="button"
            class="btn-ghost mobile-menu-btn"
            aria-label="打开导航"
            @click="mobileDrawerOpen = true"
          >
            <Icon name="menu" :size="18" />
          </button>
          <div class="toolbar-title">{{ routeTitle }}</div>
        </div>

        <div class="toolbar-trailing">
          <div
            class="conn-pill"
            :class="statusClass"
            role="status"
            aria-live="polite"
            :title="`连接次数 ${live.connects}，最新事件 ${live.lastEventId || '-'}`"
          >
            <span class="conn-dot" aria-hidden="true"></span>
            <span class="tnum">{{ statusText }}</span>
          </div>

          <button
            v-if="live.status === 'closed'"
            type="button"
            class="btn-sm"
            @click="reconnectNow"
          >
            <Icon name="refresh" :size="14" />
            立即重连
          </button>

          <form
            v-if="live.status === 'unauthorized'"
            class="token-form"
            @submit.prevent="setToken(tokenInput)"
          >
            <input
              v-model="tokenInput"
              type="password"
              size="14"
              placeholder="输入访问 Token"
              aria-label="访问 Token"
            />
            <button type="submit" class="btn-primary">保存</button>
          </form>
        </div>
      </header>

      <!-- 内容画布（Content Layer） -->
      <main class="content">
        <div class="content-inner">
          <router-view />
        </div>
      </main>
    </div>
  </div>
</template>

<style scoped>
.app-shell {
  display: flex;
  min-height: 100vh;
  background: var(--bg-canvas);
}

/* Liquid Glass Sidebar */
.sidebar {
  position: fixed;
  top: 0;
  left: 0;
  bottom: 0;
  width: var(--sidebar-w);
  z-index: 30;
  display: flex;
  flex-direction: column;
  padding: 14px 12px;
  background: var(--bg-glass-sidebar);
  -webkit-backdrop-filter: blur(26px) saturate(1.5);
  backdrop-filter: blur(26px) saturate(1.5);
  border-right: 1px solid var(--glass-border);
  transition: transform 0.24s cubic-bezier(0.22, 1, 0.36, 1), opacity 0.2s ease;
}

.app-shell.sidebar-collapsed .sidebar {
  transform: translateX(-100%);
  opacity: 0;
  pointer-events: none;
}

.sidebar-brand {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 4px 8px 16px;
}

.brand-mark {
  width: 28px;
  height: 28px;
  border-radius: 8px;
  background: var(--accent);
  color: #ffffff;
  display: inline-flex;
  align-items: center;
  justify-content: center;
  box-shadow: 0 2px 6px rgba(0, 113, 227, 0.28);
  flex-shrink: 0;
}

.brand-text {
  display: flex;
  flex-direction: column;
  min-width: 0;
}

.brand-name {
  font-size: 14px;
  font-weight: 600;
  letter-spacing: -0.01em;
  color: var(--label-primary);
  line-height: 1.25;
}

.brand-sub {
  font-size: 11px;
  color: var(--label-tertiary);
  line-height: 1.2;
}

.mobile-close {
  display: none;
  margin-left: auto;
}

.sidebar-nav {
  display: flex;
  flex-direction: column;
  gap: 18px;
  overflow-y: auto;
  padding-top: 4px;
}

.nav-group {
  display: flex;
  flex-direction: column;
  gap: 2px;
}

.nav-group-label {
  padding: 0 10px 6px;
  font-size: 11px;
  font-weight: 600;
  letter-spacing: 0.03em;
  color: var(--label-tertiary);
}

.nav-item {
  display: flex;
  align-items: center;
  gap: 9px;
  min-height: 34px;
  padding: 6px 10px;
  border-radius: 9px;
  font-size: 13.5px;
  font-weight: 500;
  color: var(--label-secondary);
  transition: background-color 0.14s ease, color 0.14s ease;
}

.nav-item:hover {
  background: var(--bg-surface-secondary);
  color: var(--label-primary);
}

.nav-item .nav-ico {
  color: var(--accent);
  opacity: 0.85;
}

.nav-item.active {
  background: var(--accent-soft);
  color: var(--accent);
  font-weight: 600;
}

.nav-item.active .nav-ico {
  opacity: 1;
}

.nav-label {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.nav-count {
  font-size: 11.5px;
  font-weight: 600;
  color: var(--label-tertiary);
  padding: 1px 6px;
  border-radius: var(--radius-pill);
  background: var(--bg-surface-secondary);
}

.nav-item.active .nav-count {
  color: var(--accent);
  background: rgba(0, 113, 227, 0.12);
}

/* Main Workspace */
.workspace {
  flex: 1;
  min-width: 0;
  margin-left: var(--sidebar-w);
  display: flex;
  flex-direction: column;
  transition: margin-left 0.24s cubic-bezier(0.22, 1, 0.36, 1);
}

.app-shell.sidebar-collapsed .workspace {
  margin-left: 0;
}

/* Liquid Glass Sticky Toolbar */
.toolbar {
  position: sticky;
  top: 0;
  z-index: 20;
  min-height: var(--toolbar-h);
  padding: 8px 24px;
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  flex-wrap: wrap;
  background: var(--bg-glass);
  -webkit-backdrop-filter: blur(24px) saturate(1.5);
  backdrop-filter: blur(24px) saturate(1.5);
  border-bottom: 1px solid var(--glass-border);
}

.toolbar-leading,
.toolbar-trailing {
  display: flex;
  align-items: center;
  gap: 10px;
}

.toolbar-title {
  font-size: 15px;
  font-weight: 600;
  letter-spacing: -0.01em;
  color: var(--label-primary);
}

.mobile-menu-btn {
  display: none;
}

.conn-pill {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  padding: 4px 10px;
  border-radius: var(--radius-pill);
  font-size: 12px;
  font-weight: 500;
  white-space: nowrap;
}

.conn-dot {
  width: 7px;
  height: 7px;
  border-radius: 50%;
  flex-shrink: 0;
}

.conn-ok {
  background: var(--ok-bg);
  color: var(--ok-fg);
}
.conn-ok .conn-dot {
  background: var(--ok-dot);
}

.conn-warn {
  background: var(--warn-bg);
  color: var(--warn-fg);
}
.conn-warn .conn-dot {
  background: var(--warn-dot);
}

.conn-bad {
  background: var(--bad-bg);
  color: var(--bad-fg);
}
.conn-bad .conn-dot {
  background: var(--bad-dot);
}

.token-form {
  display: flex;
  align-items: center;
  gap: 6px;
}

.btn-sm {
  min-height: 26px;
  padding: 3px 10px;
  font-size: 12px;
}

/* Content Canvas */
.content {
  flex: 1;
  padding: 24px 28px 40px;
}

.content-inner {
  max-width: 1320px;
  margin: 0 auto;
}

.drawer-backdrop {
  display: none;
}

/* Accessibility: Reduce Transparency */
@media (prefers-reduced-transparency: reduce) {
  .sidebar,
  .toolbar {
    -webkit-backdrop-filter: none;
    backdrop-filter: none;
  }
}

/* Compact Layout (< 860px) */
@media (max-width: 860px) {
  .workspace {
    margin-left: 0;
  }
  .desktop-sidebar-btn {
    display: none;
  }
  .mobile-menu-btn {
    display: inline-flex;
  }
  .mobile-close {
    display: inline-flex;
  }
  .sidebar {
    transform: translateX(-100%);
    opacity: 1;
    pointer-events: auto;
    width: 260px;
    box-shadow: 0 12px 40px rgba(0, 0, 0, 0.25);
  }
  .sidebar.mobile-open {
    transform: translateX(0);
  }
  .drawer-backdrop {
    display: block;
    position: fixed;
    inset: 0;
    z-index: 25;
    background: rgba(0, 0, 0, 0.36);
  }
  .toolbar {
    padding: 8px 14px;
  }
  .content {
    padding: 16px 14px 32px;
  }
  .nav-item {
    min-height: 44px;
    font-size: 15px;
  }
}
</style>
