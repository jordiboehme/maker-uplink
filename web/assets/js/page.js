// The theme button and the installer. No tracking, no requests to other servers.
const root = document.documentElement;
document.querySelector(".theme-toggle").addEventListener("click", () => {
  const dark = root.dataset.theme
    ? root.dataset.theme === "dark"
    : matchMedia("(prefers-color-scheme: dark)").matches;
  root.dataset.theme = dark ? "light" : "dark";
  try { localStorage.setItem("uplink-theme", root.dataset.theme); } catch { /* not stored */ }
});

const $ = (id) => document.getElementById(id);

function show(id) {
  for (const part of ["loading", "none", "failed", "ready"]) $(`install-${part}`).hidden = part !== id;
}

function boardRow(board, checked, onPick) {
  const label = document.createElement("label");
  label.className = "board";
  const input = document.createElement("input");
  Object.assign(input, { type: "radio", name: "board", value: board.id, checked });
  input.addEventListener("change", () => onPick(board));
  const text = document.createElement("span");
  const name = document.createElement("strong");
  name.textContent = board.name;
  const about = document.createElement("span");
  about.textContent = `${board.description} ${board.port}`;
  text.append(name, about);
  label.append(input, text);
  return label;
}

try {
  const answer = await fetch("release.json", { cache: "no-cache" });
  if (!answer.ok) throw new Error(`release.json: ${answer.status}`);
  const release = await answer.json();
  if (!release.version) {
    show("none");
  } else {
    const button = document.querySelector("esp-web-install-button");
    const pick = (board) => { button.manifest = `firmware/${board.id}/manifest.json`; };
    release.boards.forEach((board, i) => $("boards").append(boardRow(board, i === 0, pick)));
    pick(release.boards[0]);
    $("version").textContent = release.version;
    $("notes").href = release.notes;
    $("source").href = release.source;
    show("ready");
    await import("../esp-web-tools/install-button.js");
  }
} catch (error) {
  console.error(error);
  show("failed");
}
