import { defineConfig } from 'vitest/config';
import react from '@vitejs/plugin-react';

// In production the cloud service serves the built dashboard (DASHBOARD_DIR), so the
// page and the API share one origin. In development, Vite forwards API and share-page
// requests to a cloud running at DIBYT_CLOUD_URL (default http://127.0.0.1:8080).
const cloud = process.env.DIBYT_CLOUD_URL ?? 'http://127.0.0.1:8080';

export default defineConfig({
  plugins: [react()],
  server: {
    port: 3000,
    strictPort: true,
    proxy: {
      '/api': cloud,
      // Only the share page and its files, not the dashboard's /shares route.
      '^/share(\\.js|\\.css)?(\\?.*)?$': cloud,
    },
  },
  test: {
    environment: 'jsdom',
  },
});
