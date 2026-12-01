<script setup>
// The input a tile shows, picked from a list: each input's number, source and state, the current one
// marked and the inputs other tiles show tagged. Opens next to the tile (a sheet on a phone);
// Escape or a click outside closes it.
import { computed, nextTick, onMounted, onUnmounted, ref } from "vue";
import { inputLabel, live, stateKind, stateText } from "../api.js";

const props = defineProps({
  // Where the tile is on the screen (getBoundingClientRect of the tile).
  anchor: { type: Object, required: true },
  current: { type: Number, default: 0 },
  // Inputs other tiles of the layout show.
  shown: { type: Array, default: () => [] },
  title: { type: String, default: "Source" },
  note: { type: String, default: "" },
  busy: { type: Boolean, default: false },
});
const emit = defineEmits(["pick", "close"]);

const el = ref(null);
const filter = ref("");
const pos = ref({});

const maxInputs = computed(() => live.info?.max_inputs || 16);
const rows = computed(() => {
  const q = filter.value.trim().toLowerCase();
  const out = [];
  for (let n = 1; n <= maxInputs.value; ++n) {
    const input = live.inputs.find((i) => i.index === n);
    const label = inputLabel(n);
    if (q && !String(n).startsWith(q) && !label.toLowerCase().includes(q)) continue;
    const state = input?.video?.state || "not_routed";
    out.push({ n, label, state, routed: !!input?.video?.enable, shown: props.shown.includes(n) });
  }
  return out;
});

const WIDTH = 300;
function place() {
  const a = props.anchor;
  const vw = window.innerWidth;
  const vh = window.innerHeight;
  if (vw <= 600) {
    pos.value = { left: "0", right: "0", bottom: "0", maxHeight: "70vh" };
    return;
  }
  const height = Math.min(440, vh - 24);
  // Right of the tile when it fits, else left of it, else over it; vertically next to its top.
  let left = a.right + 8;
  if (left + WIDTH > vw - 12) left = a.left - WIDTH - 8;
  if (left < 12) left = Math.min(Math.max(12, a.left + a.width / 2 - WIDTH / 2), vw - WIDTH - 12);
  const top = Math.min(Math.max(12, a.top), vh - height - 12);
  pos.value = { left: `${left}px`, top: `${top}px`, width: `${WIDTH}px`, maxHeight: `${height}px` };
}

function onKey(event) {
  if (event.key === "Escape") {
    event.stopPropagation();
    emit("close");
  }
}
function onOutside(event) {
  if (el.value && !el.value.contains(event.target)) emit("close");
}

function pick(n) {
  if (!props.busy) emit("pick", n);
}

/** Enter in the filter takes the first match. */
function takeFirst() {
  if (rows.value.length) pick(rows.value[0].n);
}

onMounted(() => {
  place();
  window.addEventListener("resize", place);
  // After the click that opened it, so that click does not close it.
  setTimeout(() => document.addEventListener("pointerdown", onOutside, true));
  nextTick(() => (el.value?.querySelector('[aria-current="true"]') || el.value?.querySelector("input"))?.focus());
});
onUnmounted(() => {
  window.removeEventListener("resize", place);
  document.removeEventListener("pointerdown", onOutside, true);
});
</script>

<template>
  <div ref="el" class="picker" role="dialog" :aria-label="title" :style="pos" @keydown="onKey">
    <div class="picker-head">
      <strong>{{ title }}</strong>
      <span class="spacer"></span>
      <button class="btn small secondary" aria-label="Close" @click="emit('close')">✕</button>
    </div>
    <input v-model="filter" class="picker-filter" placeholder="Number or name" aria-label="Find an input" autocomplete="off" @keydown.enter.prevent="takeFirst" />
    <ul class="picker-list" role="listbox" :aria-label="title">
      <li v-for="r in rows" :key="r.n">
        <button
          role="option"
          :aria-selected="r.n === current"
          :aria-current="r.n === current ? 'true' : undefined"
          :class="{ off: !r.routed }"
          :disabled="busy"
          @click="pick(r.n)"
        >
          <span class="num">{{ r.n }}</span>
          <span class="label">{{ r.label }}</span>
          <span v-if="r.shown" class="tag" title="Another tile of this layout shows it">on screen</span>
          <span class="dot" :class="stateKind(r.state)" :title="stateText(r.state)"></span>
        </button>
      </li>
      <li v-if="!rows.length" class="muted small picker-none">No input matches.</li>
    </ul>
    <p v-if="note" class="note picker-note">{{ note }}</p>
  </div>
</template>
