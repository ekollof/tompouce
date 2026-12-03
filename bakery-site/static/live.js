/* Bakery live-counts widget. Same-origin fetch of the director's public
   /healthz JSON; counts only, nothing identifying. Fails silent (leaves
   the placeholder) when the endpoint is unreachable. External file so a
   strict Content-Security-Policy can allow it via script-src 'self'
   (optionally pinned by hash); no inline script needed. */
(function () {
  "use strict";
  function plural(n, one, many) {
    return n + " " + (n === 1 ? one : many);
  }
  fetch("/healthz", {cache: "no-store"}).then(function (r) {
    if (!r.ok) throw new Error("status " + r.status);
    return r.json();
  }).then(function (s) {
    if (typeof s.rooms !== "number" ||
        typeof s.members !== "number" ||
        typeof s.connections !== "number") throw new Error("shape");
    document.getElementById("bakery-live").textContent =
      plural(s.rooms, "room", "rooms") + " live \u00b7 " +
      plural(s.members, "musician", "musicians") + " \u00b7 " +
      plural(s.connections, "connection", "connections");
  }).catch(function () {
    document.getElementById("bakery-live").textContent =
      "Live stats are unreachable right now \u2014 the rooms below still work.";
  });
}());
