const at = (id) => document.getElementById(id);

async function send(method, path, body) {
  const options = { method };
  if (body) {
    options.headers = { "Content-Type": "application/json" };
    options.body = body;
  }
  const answer = await fetch(path, options);
  const text = await answer.text();
  let value = null;
  try {
    value = JSON.parse(text);
  } catch {}
  at("answer").textContent = `${method} ${path}: ${answer.status}\n${value ? JSON.stringify(value, null, 2) : text}`;
  show(value);
}

function show(value) {
  const reports = Array.isArray(value?.reports) ? value.reports : [];
  at("reports").replaceChildren(
    ...reports.map((report) => {
      const button = document.createElement("button");
      button.textContent = `${report.id} · ${report.state} · ${report.game?.title ?? "no game"} · ${report.description}`;
      button.addEventListener("click", () => get(`/api/v1/reports/${report.id}`));
      return button;
    }),
  );
  at("shot").hidden = !value?.has_screenshot;
  if (value?.has_screenshot) {
    at("shot").src = `/api/v1/reports/${value.id}/files/screenshot.png`;
  }
}

function get(path) {
  at("method").value = "GET";
  at("path").value = path;
  at("body").value = "";
  return send("GET", path);
}

at("request").addEventListener("submit", (event) => {
  event.preventDefault();
  const method = at("method").value;
  send(method, at("path").value, method === "GET" ? "" : at("body").value);
});
for (const button of document.querySelectorAll("nav button")) {
  button.addEventListener("click", () => get(button.dataset.path));
}
get("/api/v1/reports");
