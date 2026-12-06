// Cross-origin isolation for static hosts that cannot send headers (GitHub Pages), docs/web.md.
// QEMU's wasm build runs on threads, which need SharedArrayBuffer, which browsers give only to pages served
// with COOP: same-origin and COEP: require-corp. This worker adds both headers to every response of this
// site; the page registers it and reloads once (js/app.js ensureIsolated).
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));
self.addEventListener('fetch', (e) => {
  const r = e.request;
  if (r.cache === 'only-if-cached' && r.mode !== 'same-origin') return;
  e.respondWith(fetch(r).then((res) => {
    if (res.status === 0) return res;
    const h = new Headers(res.headers);
    h.set('Cross-Origin-Opener-Policy', 'same-origin');
    h.set('Cross-Origin-Embedder-Policy', 'require-corp');
    h.set('Cross-Origin-Resource-Policy', 'cross-origin');
    return new Response(res.body, { status: res.status, statusText: res.statusText, headers: h });
  }));
});
