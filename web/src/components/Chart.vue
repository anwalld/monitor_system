<script setup>
// ECharts 折线图：Apple HIG 风格语义配色、自适应明暗与侧边栏缩放
import { onMounted, onBeforeUnmount, ref, watch } from "vue";
import * as echarts from "echarts/core";
import { LineChart } from "echarts/charts";
import { GridComponent, TooltipComponent, LegendComponent } from "echarts/components";
import { CanvasRenderer } from "echarts/renderers";

echarts.use([LineChart, GridComponent, TooltipComponent, LegendComponent, CanvasRenderer]);

const props = defineProps({
  title: String,
  subtitle: String,
  series: Array,
  yAxes: { type: Array, default: () => [{}] }, // [{ name, max, fmt }]
});

const el = ref(null);
let chart = null;
let ro = null;
const darkQuery = window.matchMedia("(prefers-color-scheme: dark)");
const contrastQuery = window.matchMedia("(prefers-contrast: more)");

function cssVar(name) {
  return getComputedStyle(document.documentElement).getPropertyValue(name).trim();
}

function render() {
  if (!chart) return;
  const labelSecondary = cssVar("--label-secondary") || "#515154";
  const labelPrimary = cssVar("--label-primary") || "#1d1d1f";
  const separator = cssVar("--separator") || "rgba(60,60,67,0.12)";
  const surface = cssVar("--bg-surface") || "#ffffff";
  const palette = [
    cssVar("--chart-1") || "#007aff",
    cssVar("--chart-2") || "#34c759",
    cssVar("--chart-3") || "#ff9500",
    cssVar("--chart-4") || "#af52de",
    cssVar("--chart-5") || "#ff3b30",
    cssVar("--chart-6") || "#30b0c7",
  ];

  chart.setOption(
    {
      animation: !window.matchMedia("(prefers-reduced-motion: reduce)").matches,
      animationDuration: 280,
      color: palette,
      tooltip: {
        trigger: "axis",
        backgroundColor: surface,
        borderColor: separator,
        borderWidth: 1,
        padding: [8, 12],
        textStyle: {
          color: labelPrimary,
          fontSize: 12,
          fontFamily: cssVar("--font-mono"),
        },
        axisPointer: {
          type: "line",
          lineStyle: { color: labelSecondary, width: 1, type: "dashed" },
        },
        valueFormatter: (v) => (v == null ? "—" : Number(v).toFixed(3)),
      },
      legend: {
        bottom: 0,
        icon: "roundRect",
        itemWidth: 10,
        itemHeight: 3,
        itemGap: 14,
        textStyle: { color: labelSecondary, fontSize: 12 },
      },
      grid: {
        left: 50,
        right: props.yAxes.length > 1 ? 50 : 14,
        top: 22,
        bottom: 36,
      },
      xAxis: {
        type: "time",
        axisLabel: { color: labelSecondary, fontSize: 11, fontFamily: cssVar("--font-mono") },
        axisLine: { lineStyle: { color: separator } },
        axisTick: { show: false },
      },
      yAxis: props.yAxes.map((a) => ({
        type: "value",
        name: a.name,
        max: a.max,
        min: 0,
        nameTextStyle: { color: labelSecondary, fontSize: 11, padding: [0, 0, 4, 0] },
        axisLabel: {
          color: labelSecondary,
          fontSize: 11,
          fontFamily: cssVar("--font-mono"),
          formatter: a.fmt,
        },
        splitLine: { lineStyle: { color: separator, type: "dashed" } },
      })),
      series: (props.series || []).map((s, idx) => ({
        type: "line",
        showSymbol: false,
        symbol: "circle",
        symbolSize: 5,
        smooth: 0.2,
        connectNulls: false,
        lineStyle: { width: 2 },
        areaStyle:
          (props.series?.length || 0) <= 2
            ? {
                opacity: 0.08,
                color: palette[idx % palette.length],
              }
            : undefined,
        ...s,
      })),
    },
    true,
  );
}

onMounted(() => {
  chart = echarts.init(el.value, null, { renderer: "canvas" });
  render();
  ro = new ResizeObserver(() => chart?.resize());
  ro.observe(el.value);
  darkQuery.addEventListener("change", render);
  contrastQuery.addEventListener("change", render);
});

onBeforeUnmount(() => {
  ro?.disconnect();
  darkQuery.removeEventListener("change", render);
  contrastQuery.removeEventListener("change", render);
  chart?.dispose();
});

watch(() => props.series, render, { deep: true });
</script>

<template>
  <section class="chart-card card">
    <header class="chart-head">
      <h4 class="chart-title">{{ title }}</h4>
      <span v-if="subtitle" class="caption">{{ subtitle }}</span>
    </header>
    <div ref="el" class="chart-canvas" role="img" :aria-label="title"></div>
  </section>
</template>

<style scoped>
.chart-card {
  padding: 16px 18px 14px;
}

.chart-head {
  display: flex;
  align-items: baseline;
  justify-content: space-between;
  gap: 10px;
  margin-bottom: 6px;
}

.chart-title {
  margin: 0;
  font-size: 13.5px;
  font-weight: 600;
  color: var(--label-primary);
}

.chart-canvas {
  height: 236px;
  width: 100%;
}
</style>
