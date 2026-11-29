self.addEventListener('push', e => e.waitUntil(self.registration.showNotification('gauntlet push')));
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', e => e.waitUntil(self.clients.claim()));
