<script setup>
// SF Symbols 风格线性矢量图标（1.5px 描边，与系统字体字重对齐）
defineProps({
  name: { type: String, required: true },
  size: { type: Number, default: 16 },
});
</script>

<template>
  <svg
    class="ico"
    :width="size"
    :height="size"
    viewBox="0 0 20 20"
    fill="none"
    stroke="currentColor"
    stroke-width="1.6"
    stroke-linecap="round"
    stroke-linejoin="round"
    aria-hidden="true"
  >
    <!-- 导航图标 -->
    <template v-if="name === 'overview'">
      <rect x="2.5" y="2.5" width="6" height="6" rx="1.6" />
      <rect x="11.5" y="2.5" width="6" height="6" rx="1.6" />
      <rect x="2.5" y="11.5" width="6" height="6" rx="1.6" />
      <rect x="11.5" y="11.5" width="6" height="6" rx="1.6" />
    </template>
    <template v-else-if="name === 'events'">
      <path d="M2.5 10h3l2-5.5 3.5 11 2-5.5h4.5" />
    </template>
    <template v-else-if="name === 'diagnoses'">
      <path d="M10 2.5v2.2M10 15.3v2.2M2.5 10h2.2M15.3 10h2.2" />
      <circle cx="10" cy="10" r="4.2" />
      <circle cx="10" cy="10" r="1.2" fill="currentColor" stroke="none" />
    </template>
    <template v-else-if="name === 'chat'">
      <path d="M4.5 15.5l-1.5 2v-4.2A6.5 6.5 0 1 1 10 16.5H7.2l-2.7-1z" />
      <circle cx="7.5" cy="9.8" r="0.8" fill="currentColor" stroke="none" />
      <circle cx="10" cy="9.8" r="0.8" fill="currentColor" stroke="none" />
      <circle cx="12.5" cy="9.8" r="0.8" fill="currentColor" stroke="none" />
    </template>
    <template v-else-if="name === 'reports'">
      <path d="M5 2.75h7.2L15.5 6v11.25a1 1 0 0 1-1 1H5a1 1 0 0 1-1-1v-13.5a1 1 0 0 1 1-1z" />
      <path d="M12 2.75V6h3.5M7 9.5h6M7 12.5h6M7 15.5h3.5" />
    </template>
    <template v-else-if="name === 'settings'">
      <circle cx="10" cy="10" r="2.6" />
      <path d="M10 2.6v1.8M10 15.6v1.8M4.8 4.8l1.3 1.3M13.9 13.9l1.3 1.3M2.6 10h1.8M15.6 10h1.8M4.8 15.2l1.3-1.3M13.9 6.1l1.3-1.3" />
    </template>

    <!-- 侧边栏与控件图标 -->
    <template v-else-if="name === 'sidebar'">
      <rect x="2.5" y="3.25" width="15" height="13.5" rx="2.5" />
      <path d="M7.25 3.5v13" />
      <path d="M4.5 7h1.2M4.5 9.5h1.2" />
    </template>
    <template v-else-if="name === 'chevron-right'">
      <path d="M7.5 4.75L12.75 10 7.5 15.25" />
    </template>
    <template v-else-if="name === 'chevron-left'">
      <path d="M12.5 4.75L7.25 10l5.25 5.25" />
    </template>
    <template v-else-if="name === 'refresh'">
      <path d="M15.8 7.5A6.2 6.2 0 0 0 4.6 6.2M4.2 12.5a6.2 6.2 0 0 0 11.2 1.3" />
      <path d="M16 4v3.6h-3.6M4 16v-3.6h3.6" />
    </template>
    <template v-else-if="name === 'send'">
      <path d="M10 15.5V4.5M5.5 9L10 4.5 14.5 9" />
    </template>
    <template v-else-if="name === 'stop'">
      <rect x="5.5" y="5.5" width="9" height="9" rx="1.8" fill="currentColor" stroke="none" />
    </template>
    <template v-else-if="name === 'sparkles'">
      <path d="M10 2.5l1.5 4.5L16 8.5l-4.5 1.5L10 14.5l-1.5-4.5L4 8.5l4.5-1.5L10 2.5z" />
      <path d="M15.5 13l.6 1.8 1.8.6-1.8.6-.6 1.8-.6-1.8-1.8-.6 1.8-.6.6-1.8z" />
    </template>
    <template v-else-if="name === 'menu'">
      <path d="M3.5 6h13M3.5 10h13M3.5 14h13" />
    </template>
    <template v-else-if="name === 'close'">
      <path d="M5.5 5.5l9 9M14.5 5.5l-9 9" />
    </template>

    <!-- 语义状态图标（避免仅靠颜色传达状态） -->
    <template v-else-if="name === 'status-normal'">
      <circle cx="10" cy="10" r="7" />
      <path d="M7 10.2l2 2 4-4.2" />
    </template>
    <template v-else-if="name === 'status-slow_start'">
      <circle cx="10" cy="10" r="7" />
      <path d="M10 6.5v3.8l2.5 1.5" />
    </template>
    <template v-else-if="name === 'status-evicted'">
      <circle cx="10" cy="10" r="7" />
      <path d="M7.5 7.5l5 5M12.5 7.5l-5 5" />
    </template>
    <template v-else-if="name === 'status-rescue'">
      <path d="M10.8 3L5.5 10.8h4.2L9.2 17l5.3-7.8h-4.2L10.8 3z" />
    </template>
    <template v-else-if="name === 'status-offline'">
      <circle cx="10" cy="10" r="7" stroke-dasharray="2.5 2.5" />
      <path d="M7 10h6" />
    </template>
    <template v-else-if="name === 'warn'">
      <path d="M10 3.2L17 15.8a1 1 0 0 1-.87 1.5H3.87A1 1 0 0 1 3 15.8L10 3.2z" />
      <path d="M10 8v3.6" />
      <circle cx="10" cy="14.2" r="0.7" fill="currentColor" stroke="none" />
    </template>
    <template v-else-if="name === 'info'">
      <circle cx="10" cy="10" r="7" />
      <path d="M10 9.2v4.2" />
      <circle cx="10" cy="6.6" r="0.7" fill="currentColor" stroke="none" />
    </template>
    <template v-else-if="name === 'server'">
      <rect x="3" y="3.5" width="14" height="5" rx="1.4" />
      <rect x="3" y="11.5" width="14" height="5" rx="1.4" />
      <circle cx="6" cy="6" r="0.8" fill="currentColor" stroke="none" />
      <circle cx="6" cy="14" r="0.8" fill="currentColor" stroke="none" />
    </template>
  </svg>
</template>

<style scoped>
.ico {
  flex-shrink: 0;
  display: inline-block;
  vertical-align: -0.15em;
}
</style>
