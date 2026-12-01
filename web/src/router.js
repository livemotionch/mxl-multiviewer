// The page in the address: #<page> or #<page>/<argument> (the layout editor is #layouts/<name>).
import { reactive } from "vue";

export const route = reactive({ page: "", arg: "" });

// Links from before 1.6 (#layout) open the layouts page.
const ALIASES = { layout: "layouts" };

function read() {
  const hash = location.hash.slice(1);
  const at = hash.indexOf("/");
  const page = at < 0 ? hash : hash.slice(0, at);
  route.page = ALIASES[page] || page;
  try {
    route.arg = at < 0 ? "" : decodeURIComponent(hash.slice(at + 1));
  } catch {
    route.arg = "";
  }
}

export function followHash() {
  read();
  window.addEventListener("hashchange", read);
  return () => window.removeEventListener("hashchange", read);
}

export function navigate(page, arg = "") {
  location.hash = arg ? `${page}/${encodeURIComponent(arg)}` : page;
  read();
}
