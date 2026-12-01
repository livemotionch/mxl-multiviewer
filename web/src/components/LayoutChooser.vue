<script setup>
// "Change layout" of the preview: the saved layouts as drawings; pick one and put it on the head.
// A modal dialog, so the layout on air never changes from a stray click.
import { computed, onMounted, ref } from "vue";
import { api, live } from "../api.js";
import { editor, loadBook } from "../editor.js";
import { navigate } from "../router.js";
import LayoutThumb from "./LayoutThumb.vue";

const props = defineProps({ head: { type: Number, required: true } });
const emit = defineEmits(["close", "done"]);

const dlg = ref(null);
const chosen = ref("");
const busy = ref(false);
const error = ref("");

const heads = computed(() => live.info?.outputs || 1);
const current = computed(() => live.outputs.find((o) => o.index === props.head)?.layout || "");
const layouts = computed(() => editor.book?.layouts || []);

async function take(name = chosen.value) {
  if (!name || name === current.value) return;
  busy.value = true;
  error.value = "";
  try {
    // One head: activate in the book (kept across restarts). Several: switch this head only.
    if (heads.value > 1) await api.put(`/api/v1/outputs/${props.head}`, { layout: name });
    else {
      await api.post(`/api/v1/layouts/${encodeURIComponent(name)}/activate`);
      if (editor.book) editor.book.active = name;
    }
    emit("done", heads.value > 1 ? `${name} is on output ${props.head}.` : `${name} is on air.`);
    close();
  } catch (e) {
    error.value = e.message;
  } finally {
    busy.value = false;
  }
}

function close() {
  dlg.value?.close();
}

function edit() {
  close();
  navigate("layouts");
}

onMounted(async () => {
  chosen.value = current.value;
  dlg.value.showModal();
  try {
    // Fresh, so layouts saved elsewhere show.
    await loadBook(editor.current || current.value);
  } catch (e) {
    error.value = e.message;
  }
});
</script>

<template>
  <dialog ref="dlg" class="chooser" aria-labelledby="chooser-title" @close="emit('close')" @click.self="close">
    <div class="chooser-inner">
      <div class="toolbar">
        <h2 id="chooser-title" class="page-title">Change layout{{ heads > 1 ? ` of output ${head}` : "" }}</h2>
        <span class="spacer"></span>
        <button class="btn small secondary" aria-label="Close" @click="close">✕</button>
      </div>
      <p class="note">The layout switches at the next frame. The output flow and the routing stay as they are.</p>
      <div v-if="!layouts.length && !error" class="muted">Loading layouts…</div>
      <ul class="chooser-grid" role="listbox" aria-label="Layouts">
        <li v-for="l in layouts" :key="l.name">
          <button
            role="option"
            :aria-selected="chosen === l.name"
            :class="{ current: l.name === current }"
            @click="chosen = l.name"
            @dblclick="take(l.name)"
          >
            <LayoutThumb :layout="l" />
            <span class="chooser-name">
              {{ l.name }}
              <span v-if="l.name === current" class="pill bad">on air</span>
            </span>
          </button>
        </li>
      </ul>
      <div v-if="error" class="msg err">{{ error }}</div>
      <div class="actions">
        <button class="btn secondary" @click="edit">Edit layouts…</button>
        <span class="spacer"></span>
        <button class="btn secondary" @click="close">Cancel</button>
        <button class="btn" :disabled="busy || !chosen || chosen === current" @click="take()">
          {{ chosen && chosen !== current ? `Take ${chosen}` : "Take" }}
        </button>
      </div>
    </div>
  </dialog>
</template>
