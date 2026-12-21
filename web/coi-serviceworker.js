/*
 * Cross-origin isolation for hosts that cannot set HTTP headers (GitHub
 * Pages). The browser build uses threads, which need SharedArrayBuffer, which
 * browsers only give to a page served with
 *   Cross-Origin-Opener-Policy: same-origin
 *   Cross-Origin-Embedder-Policy: require-corp
 * This file is both the page script and the service worker: on the page it
 * registers itself and reloads once; as the worker it adds the two headers to
 * every same-origin response, so the reloaded page is cross-origin isolated.
 * Same idea as https://github.com/gzuidhof/coi-serviceworker (MIT), written
 * here from scratch. A host that sends the headers itself (web/serve.py) does
 * not need it: the page sees crossOriginIsolated already and does nothing.
 */
if (typeof window === 'undefined') {
  // Service worker side.
  self.addEventListener('install', () => self.skipWaiting());
  self.addEventListener('activate', (event) => event.waitUntil(self.clients.claim()));
  self.addEventListener('fetch', (event) => {
    const request = event.request;
    if (request.cache === 'only-if-cached' && request.mode !== 'same-origin') return;
    event.respondWith(
      fetch(request).then((response) => {
        if (response.status === 0) return response; // opaque: leave alone
        const headers = new Headers(response.headers);
        headers.set('Cross-Origin-Embedder-Policy', 'require-corp');
        headers.set('Cross-Origin-Opener-Policy', 'same-origin');
        headers.set('Cross-Origin-Resource-Policy', 'same-origin');
        return new Response(response.body, {
          status: response.status,
          statusText: response.statusText,
          headers,
        });
      })
    );
  });
} else {
  // Page side.
  (() => {
    if (window.crossOriginIsolated) return;
    if (!window.isSecureContext || !('serviceWorker' in navigator)) {
      console.warn('coi-serviceworker: needs https (or localhost) and service workers');
      return;
    }
    // One reload per session, so a browser that refuses still shows the page
    // (with the "not cross-origin isolated" message) instead of looping.
    const key = 'misrc-coi-reloaded';
    navigator.serviceWorker.register(document.currentScript.src).then((registration) => {
      const reload = () => {
        if (sessionStorage.getItem(key)) return;
        sessionStorage.setItem(key, '1');
        window.location.reload();
      };
      if (registration.active && !navigator.serviceWorker.controller) reload();
      registration.addEventListener('updatefound', () => {
        const worker = registration.installing;
        if (!worker) return;
        worker.addEventListener('statechange', () => {
          if (worker.state === 'activated') reload();
        });
      });
      if (navigator.serviceWorker.controller) sessionStorage.removeItem(key);
    }, (error) => console.error('coi-serviceworker: register failed', error));
  })();
}
