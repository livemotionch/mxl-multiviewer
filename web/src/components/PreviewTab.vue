<script setup>
// Preview (§8.1): one output head (WebRTC or JPEG, §8.4) and its counters. A click on a tile of the
// picture picks the input it shows (saved into the layout on air, so it changes at the next frame);
// "Change layout" opens the layouts as drawings (LayoutChooser).
import { computed, onMounted, onUnmounted, ref, watch } from "vue";
import { inputLabel, live, shortId } from "../api.js";
import { byZ, editor, loadBook, setTileInput } from "../editor.js";
import { navigate } from "../router.js";
import HeadView from "./HeadView.vue";
import LayoutChooser from "./LayoutChooser.vue";
import LayoutThumb from "./LayoutThumb.vue";
import Pill from "./Pill.vue";
import SourcePicker from "./SourcePicker.vue";

const head = ref(1);
const stamp = ref(Date.now());
const msg = ref({ kind: "", text: "" });
const choosing = ref(false);
// The source picker of a tile: { id, anchor }.
const picking = ref(null);
const busy = ref(false);
// When the late counter last went up, to tell "late now" from "late once".
const lateAt = ref(0);
let timer = 0;

const heads = computed(() => live.info?.outputs || 1);
const fps = computed(() => live.info?.preview_fps || 5);
const output = computed(() => live.outputs.find((o) => o.index === head.value));
const webrtc = computed(() => live.info?.preview_mode === "webrtc");
const lateNow = computed(() => stamp.value - lateAt.value < 5000);
const layoutName = computed(() => output.value?.layout || "");
// The saved layout on air (not the editor's unsaved draft: that is not on the output).
const layout = computed(() => {
  const text = editor.saved[layoutName.value];
  return text === undefined ? null : JSON.parse(text);
});
const inputTiles = computed(() => (layout.value ? byZ(layout.value).filter((t) => t.content === "input") : []));
const pickTile = computed(() => inputTiles.value.find((t) => t.id === picking.value?.id) || null);
// Other heads that show this layout: a source change shows there too.
const alsoOn = computed(() => live.outputs.filter((o) => o.index !== head.value && o.layout === layoutName.value).map((o) => o.index));
const pickNote = computed(() => {
  const also = alsoOn.value.length ? ` It also changes output ${alsoOn.value.join(", ")}, which shows this layout.` : "";
  return `Saved into layout ${layoutName.value}, on air at the next frame.${also}`;
});

watch(
  () => output.value?.late,
  (late, before) => {
    if (before !== undefined && late > before) lateAt.value = Date.now();
  },
);
watch(head, () => {
  msg.value = { kind: "", text: "" };
  picking.value = null;
});
// A layout the page has not loaded yet (saved elsewhere): load the book again.
watch(layoutName, (name) => {
  if (name && editor.book && editor.saved[name] === undefined) loadBook(name).catch(() => {});
});
watch(fps, restart);

function restart() {
  clearInterval(timer);
  timer = setInterval(() => (stamp.value = Date.now()), 1000 / fps.value);
}

function pct(v) {
  return `${(v * 100).toFixed(4)}%`;
}

function openPicker(tile, event) {
  msg.value = { kind: "", text: "" };
  picking.value = { id: tile.id, anchor: event.currentTarget.getBoundingClientRect() };
}

async function pickSource(n) {
  const tile = pickTile.value;
  if (!tile) return;
  if (n === tile.input) {
    picking.value = null;
    return;
  }
  busy.value = true;
  try {
    await setTileInput(layoutName.value, tile.id, n);
    msg.value = { kind: "ok", text: `Tile ${tile.id} shows input ${n} (${inputLabel(n)}).` };
    picking.value = null;
  } catch (e) {
    msg.value = { kind: "err", text: e.message };
  } finally {
    busy.value = false;
  }
}

function edit() {
  navigate("layouts", layoutName.value);
}

onMounted(async () => {
  restart();
  try {
    await loadBook(editor.current || layoutName.value);
  } catch (e) {
    msg.value = { kind: "err", text: e.message };
  }
});
onUnmounted(() => clearInterval(timer));
</script>

<template>
  <div class="preview-grid">
    <div class="panel">
      <h3>
        Output {{ head }}
        <span class="spacer"></span>
        <span v-if="heads > 1" class="seg" role="group" aria-label="Output head">
          <button v-for="h in heads" :key="h" :aria-pressed="head === h" @click="head = h">Head {{ h }}</button>
        </span>
      </h3>
      <HeadView :head="head">
        <template #overlay>
          <div class="hits" :class="{ picking: !!picking }">
            <button
              v-for="t in inputTiles"
              :key="t.id"
              class="hit"
              :class="{ active: picking?.id === t.id }"
              :style="{ left: pct(t.rect.x), top: pct(t.rect.y), width: pct(t.rect.w), height: pct(t.rect.h), zIndex: t.z + 1 }"
              :aria-label="`Tile ${t.id}: input ${t.input}, ${inputLabel(t.input)}. Choose its source`"
              :aria-expanded="picking?.id === t.id"
              @click="openPicker(t, $event)"
            >
              <span class="hit-chip">IN {{ t.input }} · {{ inputLabel(t.input) }} <span aria-hidden="true">▾</span></span>
            </button>
          </div>
        </template>
      </HeadView>
      <p class="note">
        Click a tile on the picture to choose its source.
        <template v-if="webrtc">
          WebRTC picture of the output at {{ fps }} frames per second: every head is in one H.264 stream (MV_PREVIEW_MODE, MV_PREVIEW_FPS).
        </template>
        <template v-else>Picture of the output at {{ fps }} frames per second (MV_PREVIEW_FPS, MV_PREVIEW_WIDTH).</template>
        Audio is not previewed.
      </p>
      <div v-if="msg.text" class="msg" :class="msg.kind">{{ msg.text }}</div>
    </div>
    <div>
      <div class="panel">
        <h3>Layout</h3>
        <div class="layout-now">
          <LayoutThumb v-if="layout" :layout="layout" />
          <div>
            <div class="layout-now-name">{{ layoutName || "–" }}</div>
            <div class="small muted">{{ inputTiles.length }} source{{ inputTiles.length === 1 ? "" : "s" }}{{ alsoOn.length ? ` · also on output ${alsoOn.join(", ")}` : "" }}</div>
          </div>
        </div>
        <div class="actions" style="justify-content: flex-start">
          <button class="btn secondary" :disabled="!output" @click="choosing = true">Change layout…</button>
          <button class="btn secondary" :disabled="!layoutName" @click="edit">Edit</button>
        </div>
      </div>
      <div class="panel">
        <h3>Status</h3>
        <dl v-if="output" class="kv">
          <dt>Format</dt>
          <dd><Pill :text="output.format" kind="neutral" /></dd>
          <dt>Timing</dt>
          <dd><Pill :text="lateNow ? 'late frames' : 'on time'" :kind="lateNow ? 'warn' : 'ok'" /></dd>
          <dt>Frames</dt>
          <dd>{{ output.frames.toLocaleString() }}</dd>
          <dt>Late / missed</dt>
          <dd>{{ output.late }} / {{ output.missed }}</dd>
          <dt>Compose</dt>
          <dd>{{ output.compose_ms.toFixed(1) }} ms on {{ output.backend.toUpperCase() }}</dd>
          <dt>Audio follows</dt>
          <dd>{{ output.audio_follow ? `input ${output.audio_follow} (${output.audio_channels} channels)` : "off" }}</dd>
          <dt>Video flow</dt>
          <dd><code :title="output.video_flow_id">{{ shortId(output.video_flow_id) }}</code></dd>
          <dt>Audio flow</dt>
          <dd><code v-if="output.audio_flow_id" :title="output.audio_flow_id">{{ shortId(output.audio_flow_id) }}</code><span v-else class="muted">none</span></dd>
          <dt>Domain</dt>
          <dd><code :title="output.domain_id">{{ shortId(output.domain_id) }}</code></dd>
        </dl>
        <div v-else class="muted">Waiting for the output…</div>
      </div>
    </div>
  </div>
  <SourcePicker
    v-if="picking && pickTile"
    :anchor="picking.anchor"
    :current="pickTile.input"
    :shown="inputTiles.filter((t) => t !== pickTile).map((t) => t.input)"
    :title="`Source of tile ${pickTile.id}`"
    :note="pickNote"
    :busy="busy"
    @pick="pickSource"
    @close="picking = null"
  />
  <LayoutChooser v-if="choosing" :head="head" @close="choosing = false" @done="(text) => (msg = { kind: 'ok', text })" />
</template>
