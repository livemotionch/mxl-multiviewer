<script setup>
// A small drawing of a layout: its tiles with the input number, or what else they show.
import { computed } from "vue";
import { byZ } from "../editor.js";

const props = defineProps({
  layout: { type: Object, required: true },
  // Aspect of the output the layout is drawn for (width / height).
  aspect: { type: Number, default: 16 / 9 },
});

const H = 90;
const W = computed(() => Math.round(H * props.aspect));
const SHORT = { clock: "◷", label: "Aa", image: "▣", empty: "" };
const tiles = computed(() =>
  byZ(props.layout).map((t) => ({
    id: t.id,
    x: t.rect.x * W.value,
    y: t.rect.y * H,
    w: t.rect.w * W.value,
    h: t.rect.h * H,
    kind: t.content,
    text: t.content === "input" ? String(t.input) : SHORT[t.content] ?? "",
  })),
);
</script>

<template>
  <svg class="thumb" :viewBox="`0 0 ${W} ${H}`" role="img" :aria-label="`Layout ${layout.name}, ${layout.tiles.length} tiles`">
    <rect :width="W" :height="H" :fill="layout.background || '#101010'" />
    <g v-for="t in tiles" :key="t.id" :class="t.kind">
      <rect :x="t.x + 0.6" :y="t.y + 0.6" :width="Math.max(0, t.w - 1.2)" :height="Math.max(0, t.h - 1.2)" rx="1" />
      <text v-if="t.text && t.h > 9 && t.w > 9" :x="t.x + t.w / 2" :y="t.y + t.h / 2" :font-size="Math.min(t.h * 0.42, t.w * 0.42, 22)">{{ t.text }}</text>
    </g>
  </svg>
</template>
