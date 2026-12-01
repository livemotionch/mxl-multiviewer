<script setup>
// Layouts (§8.1): the layout book as cards (a drawing of the tiles, where it is on air, start layout,
// unsaved edits), with New, Import / export, Activate and Delete. A card opens the editor
// (#layouts/<name>, LayoutTab).
import { computed, nextTick, onMounted, ref } from "vue";
import { api, clone, download, live } from "../api.js";
import { PRESETS, draftOf, editor, isDirty, layoutNames, loadBook, migrateTiles, newLayout, removeLayout } from "../editor.js";
import { navigate } from "../router.js";
import LayoutThumb from "./LayoutThumb.vue";
import Pill from "./Pill.vue";

const msg = ref({ kind: "", text: "" });
const form = ref(""); // "", "new", "import"
const formName = ref("");
const formFrom = ref("");
const importText = ref("");
const confirming = ref("");
const nameEl = ref(null);

const heads = computed(() => live.outputs.length);
const cards = computed(() =>
  layoutNames().map((name) => {
    const layout = editor.drafts[name] || (editor.saved[name] !== undefined ? JSON.parse(editor.saved[name]) : null);
    const onAir = live.outputs.filter((o) => o.layout === name).map((o) => o.index);
    const isNew = editor.saved[name] === undefined;
    return {
      name,
      layout,
      onAir,
      isNew,
      dirty: isDirty(name),
      start: live.outputs.filter((o) => o.start_layout === name).map((o) => o.index),
      preset: PRESETS.includes(name),
      deletable: !isNew && !onAir.length && name !== editor.book?.active && !PRESETS.includes(name),
    };
  }),
);

function say(kind, text) {
  msg.value = { kind, text };
}

async function run(action, done) {
  try {
    await action();
    if (done) say("ok", done);
  } catch (e) {
    say("err", e.message);
  }
}

const plural = (n, word) => `${n} ${word}${n === 1 ? "" : "s"}`;

function heads_(list) {
  if (heads.value <= 1) return "on air";
  return `on air · output ${list.join(", ")}`;
}

function open(name) {
  navigate("layouts", name);
}

function openForm(kind) {
  form.value = form.value === kind ? "" : kind;
  formName.value = "";
  formFrom.value = "";
  say("", "");
  if (kind === "new") nextTick(() => nameEl.value?.focus());
}

function submitNew() {
  const name = formName.value.trim();
  if (!name) return say("err", "Enter a name.");
  if (name.includes("/")) return say("err", "A name cannot contain /.");
  if (layoutNames().includes(name)) return say("err", `A layout called ${name} exists already.`);
  if (formFrom.value) {
    editor.current = formFrom.value;
    draftOf(formFrom.value);
  }
  newLayout(name, !!formFrom.value);
  form.value = "";
  open(name);
}

function activate(name) {
  run(async () => {
    await api.post(`/api/v1/layouts/${encodeURIComponent(name)}/activate`);
    editor.book.active = name;
  }, heads.value > 1 ? `${name} is on air on every output.` : `${name} is on air.`);
}

function remove(name) {
  run(async () => {
    await removeLayout(name);
    confirming.value = "";
  }, `Deleted ${name}.`);
}

async function exportBook() {
  const book = await api.get("/api/v1/layouts");
  download("layouts.json", JSON.stringify(book, null, 2));
}

function onImportFile(ev) {
  const file = ev.target.files[0];
  if (file) file.text().then((text) => (importText.value = text));
}

/** One layout opens in the editor (unsaved); a book ({layouts: [...]}) replaces all layouts. */
function submitImport() {
  let doc;
  try {
    doc = JSON.parse(importText.value);
  } catch (e) {
    return say("err", `Not JSON: ${e.message}`);
  }
  if (Array.isArray(doc?.layouts)) {
    return run(async () => {
      const result = await api.post("/api/v1/config/import", { layouts: doc });
      editor.drafts = {};
      await loadBook(editor.current);
      form.value = "";
      importText.value = "";
      const moved = result?.heads_moved || [];
      const note = moved.length ? ` Output ${moved.join(", ")} now shows ${editor.book.active}: its layout is not in the import.` : "";
      say("ok", `Imported ${doc.layouts.length} layouts.${note}`);
    });
  }
  if (!Array.isArray(doc?.tiles)) return say("err", "Expected one layout (with tiles) or a layout book (with layouts).");
  const name = String(doc.name || "imported").trim();
  editor.drafts[name] = migrateTiles({ version: 1, background: "#101010", ...clone(doc), name });
  form.value = "";
  importText.value = "";
  open(name);
}

onMounted(() => {
  if (!editor.book) run(() => loadBook(live.outputs[0]?.layout));
});
</script>

<template>
  <div class="panel">
    <div class="toolbar">
      <h2 class="page-title">Layouts</h2>
      <span v-if="editor.book" class="small muted">{{ plural(cards.length, "layout") }}</span>
      <span class="spacer"></span>
      <button class="btn" :aria-pressed="form === 'new'" @click="openForm('new')">New layout…</button>
      <button class="btn secondary" :aria-pressed="form === 'import'" @click="openForm('import')">Import / export…</button>
    </div>
    <form v-if="form === 'new'" class="inline-form" @submit.prevent="submitNew">
      <label for="new-name">Name</label>
      <input id="new-name" ref="nameEl" v-model="formName" maxlength="64" autocomplete="off" />
      <label for="new-from">Start from</label>
      <select id="new-from" v-model="formFrom" class="auto">
        <option value="">an empty canvas</option>
        <option v-for="name in layoutNames()" :key="name" :value="name">a copy of {{ name }}</option>
      </select>
      <button class="btn" type="submit">Create and edit</button>
      <button class="btn secondary" type="button" @click="form = ''">Cancel</button>
    </form>
    <div v-if="form === 'import'" class="inline-form" style="display: block">
      <p class="note">Paste or open a JSON file: one layout opens in the editor (save it to keep it), a layout book (<code>{"layouts": [...]}</code>) replaces every layout.</p>
      <input type="file" accept="application/json,.json" aria-label="Open a JSON file" @change="onImportFile" />
      <textarea v-model="importText" aria-label="Layout JSON" placeholder='{"name": "my wall", "tiles": [...]}'></textarea>
      <div class="actions">
        <button class="btn secondary" @click="exportBook">Export all layouts</button>
        <span class="spacer"></span>
        <button class="btn secondary" @click="form = ''">Close</button>
        <button class="btn" :disabled="!importText.trim()" @click="submitImport">Import</button>
      </div>
    </div>
    <div v-if="msg.text" class="msg" :class="msg.kind">{{ msg.text }}</div>
  </div>

  <div v-if="!editor.book" class="panel muted">Loading layouts…</div>
  <ul v-else class="layout-cards">
    <li v-for="c in cards" :key="c.name" class="layout-card" :class="{ live: c.onAir.length }">
      <button class="layout-card-open" :aria-label="`Edit ${c.name}`" @click="open(c.name)">
        <LayoutThumb v-if="c.layout" :layout="c.layout" />
      </button>
      <div class="layout-card-body">
        <div class="layout-card-name">
          <strong :title="c.name">{{ c.name }}</strong>
          <span class="small muted">{{ plural(c.layout?.tiles.length ?? 0, "tile") }}</span>
        </div>
        <div class="layout-card-pills">
          <Pill v-if="c.onAir.length" :text="heads_(c.onAir)" kind="bad" />
          <Pill v-if="c.isNew" text="not saved yet" kind="warn" />
          <Pill v-else-if="c.dirty" text="unsaved changes" kind="warn" />
          <Pill v-if="c.start.length" :text="heads > 1 ? `start layout · output ${c.start.join(', ')}` : 'start layout'" kind="neutral" />
          <Pill v-if="c.preset" text="preset" kind="neutral" />
        </div>
        <div v-if="confirming === c.name" class="layout-card-actions">
          <span class="small">Delete {{ c.name }}?</span>
          <span class="spacer"></span>
          <button class="btn small secondary" @click="confirming = ''">Cancel</button>
          <button class="btn small danger" @click="remove(c.name)">Delete</button>
        </div>
        <div v-else class="layout-card-actions">
          <button class="btn small" @click="open(c.name)">Edit</button>
          <button
            class="btn small secondary"
            :disabled="c.isNew || c.onAir.length === heads"
            :title="c.isNew ? 'Save the layout first' : heads > 1 ? 'Put it on every output' : 'Put it on air'"
            @click="activate(c.name)"
          >
            Activate
          </button>
          <span class="spacer"></span>
          <button
            v-if="!c.preset"
            class="btn small secondary"
            :disabled="!c.deletable"
            :title="c.isNew ? 'Not saved yet: Discard it in the editor' : c.onAir.length || c.name === editor.book?.active ? 'A layout on air or the active layout cannot be deleted' : ''"
            @click="confirming = c.name"
          >
            Delete…
          </button>
        </div>
      </div>
    </li>
  </ul>
</template>
