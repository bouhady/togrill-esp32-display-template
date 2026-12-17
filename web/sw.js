// Service worker: lets the installed app open without a network.
//
// Own files are network-first, so a deploy shows up on the next load and the
// cache is only the offline fallback. The Firebase SDK URLs carry a version and
// never change, so those are cache-first. Everything else (database, auth)
// is left to the browser: temperatures are never served from a cache.
'use strict';

const CACHE = 'grill-v1';  // bump when the SDK version or this file list changes
const SDK = 'https://www.gstatic.com/firebasejs/10.12.2/';  // same as index.html
const SHELL = [
  '/', '/styles.css', '/app.js', '/firebase-config.js', '/manifest.webmanifest',
  '/icons/icon-192.png',
  SDK + 'firebase-app-compat.js',
  SDK + 'firebase-auth-compat.js',
  SDK + 'firebase-database-compat.js',
];

self.addEventListener('install', (event) => {
  self.skipWaiting();
  event.waitUntil(caches.open(CACHE).then((cache) => cache.addAll(SHELL)));
});

self.addEventListener('activate', (event) => {
  event.waitUntil(
    caches.keys()
      .then((keys) => Promise.all(
        keys.filter((k) => k.startsWith('grill-') && k !== CACHE).map((k) => caches.delete(k))))
      .then(() => self.clients.claim()));
});

async function networkFirst(request, key) {
  const cache = await caches.open(CACHE);
  try {
    const response = await fetch(request);
    if (response.ok) await cache.put(key, response.clone());
    return response;
  } catch (err) {
    const hit = await cache.match(key);
    if (hit) return hit;
    throw err;
  }
}

self.addEventListener('fetch', (event) => {
  const { request } = event;
  if (request.method !== 'GET') return;
  const url = new URL(request.url);

  if (url.href.startsWith(SDK)) {
    event.respondWith(caches.match(url.href).then((hit) => hit || fetch(request)));
    return;
  }
  // Firebase Hosting serves the sign-in pages under /__/; leave them alone.
  if (url.origin !== self.location.origin || url.pathname.startsWith('/__/')) return;

  // Every page URL is the same index.html, whatever its ?device= says.
  if (request.mode === 'navigate') event.respondWith(networkFirst(request, '/'));
  else if (SHELL.includes(url.pathname)) event.respondWith(networkFirst(request, url.pathname));
});
