<script setup>
import { computed, onMounted, onUnmounted } from "vue";
import { live, startLive, stopLive } from "./api.js";
import { followHash, navigate, route } from "./router.js";
import Pill from "./components/Pill.vue";
import PreviewTab from "./components/PreviewTab.vue";
import LayoutTab from "./components/LayoutTab.vue";
import LayoutsPage from "./components/LayoutsPage.vue";
import InputsTab from "./components/InputsTab.vue";
import AlarmsTab from "./components/AlarmsTab.vue";
import SettingsTab from "./components/SettingsTab.vue";

const tabs = [
  { id: "preview", label: "Preview", component: PreviewTab, full: true },
  { id: "layouts", label: "Layouts", component: LayoutsPage, full: true },
  { id: "inputs", label: "Inputs", component: InputsTab },
  { id: "alarms", label: "Alarms", component: AlarmsTab },
  { id: "settings", label: "Settings", component: SettingsTab },
];

const current = computed(() => (tabs.some((t) => t.id === route.page) ? route.page : "preview"));
const tab = computed(() => tabs.find((t) => t.id === current.value));
// #layouts/<name> is the editor of that layout.
const page = computed(() => (current.value === "layouts" && route.arg ? { component: LayoutTab, props: { name: route.arg } } : { component: tab.value.component, props: {} }));

function go(id) {
  navigate(id);
}
let unfollow = () => {};

const head = computed(() => live.outputs[0]);
const routed = computed(() => live.inputs.filter((i) => i.video?.enable).length);

onMounted(() => {
  unfollow = followHash();
  startLive();
});
onUnmounted(() => {
  unfollow();
  stopLive();
});
</script>

<template>
  <header>
    <h1>mxl-multiviewer</h1>
    <span v-if="live.info" class="node">
      {{ live.info.label }} · {{ head?.format || "–" }} · {{ routed }} of {{ live.info.max_inputs }} inputs routed
    </span>
    <span class="spacer"></span>
    <Pill v-if="head" :text="head.backend.toUpperCase()" kind="neutral" />
    <Pill :text="live.alarms.length ? `${live.alarms.length} alarm${live.alarms.length > 1 ? 's' : ''}` : 'no alarms'" :kind="live.alarms.length ? 'bad' : 'ok'" />
    <Pill :text="live.connected ? 'live' : 'offline'" :kind="live.connected ? 'ok' : 'bad'" />
    <span v-if="live.info" class="muted small">
      v{{ live.info.version }} · MXL {{ live.info.mxl_revision.slice(0, 7) }} · {{ live.info.outputs }} head{{ live.info.outputs > 1 ? "s" : "" }}
    </span>
  </header>
  <div v-if="live.error" class="banner bad">{{ live.error }}</div>
  <div v-else-if="live.everConnected && !live.connected" class="banner warn">Live updates lost. Reconnecting; values refresh every 2 s meanwhile.</div>
  <div v-if="live.restartKeys.length" class="banner warn">
    Restart required to apply {{ live.restartKeys.join(", ") }}.
    <button class="btn small secondary" @click="go('settings')">Settings</button>
  </div>
  <nav>
    <button
      v-for="t in tabs"
      :key="t.id"
      :class="{ active: current === t.id }"
      :aria-current="current === t.id ? 'page' : undefined"
      @click="go(t.id)"
    >
      {{ t.label }}<span v-if="t.id === 'alarms' && live.alarms.length" class="count">{{ live.alarms.length }}</span>
    </button>
  </nav>
  <main :class="{ full: tab.full }">
    <component :is="page.component" v-bind="page.props" />
  </main>
</template>
