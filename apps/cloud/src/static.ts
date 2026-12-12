// Serves the built web dashboard (apps/dashboard/dist) from the same origin as the API.
// Every file is read into memory once at start, so a request can only ever get one of
// those files: request paths never reach the filesystem.
import { readdirSync, readFileSync, statSync } from 'node:fs';
import path from 'node:path';

export interface StaticFile {
  body: Buffer;
  contentType: string;
  cacheControl: string;
}

const TYPES: Record<string, string> = {
  '.html': 'text/html; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.svg': 'image/svg+xml',
  '.png': 'image/png',
  '.ico': 'image/x-icon',
  '.woff2': 'font/woff2',
  '.txt': 'text/plain; charset=utf-8',
};
const MAX_FILES = 1000;
const MAX_TOTAL_BYTES = 50 * 1024 * 1024;

/**
 * Loads a built dashboard. Returns a lookup: a file for a known path, index.html for
 * an app route (a path with no file extension), or null.
 */
export function loadDashboard(dir: string): (pathname: string) => StaticFile | null {
  const files = new Map<string, StaticFile>();
  let total = 0;
  const walk = (folder: string, prefix: string) => {
    for (const entry of readdirSync(folder, { withFileTypes: true })) {
      const full = path.join(folder, entry.name);
      if (entry.isDirectory()) {
        walk(full, `${prefix}${entry.name}/`);
        continue;
      }
      const type = TYPES[path.extname(entry.name).toLowerCase()];
      if (!entry.isFile() || !type) continue; // links and unknown types are never served
      total += statSync(full).size;
      if (files.size >= MAX_FILES || total > MAX_TOTAL_BYTES) throw new Error(`dashboard in ${dir} is too large`);
      // Vite puts content-hashed files in assets/: they never change, so browsers may keep them.
      const hashed = prefix === '/assets/';
      files.set(`${prefix}${entry.name}`, {
        body: readFileSync(full),
        contentType: type,
        cacheControl: hashed ? 'public, max-age=31536000, immutable' : 'no-cache',
      });
    }
  };
  walk(dir, '/');
  const index = files.get('/index.html');
  if (!index) throw new Error(`no index.html in ${dir}; run "npm run build" in apps/dashboard`);

  return (pathname) => {
    if (pathname.startsWith('/api/')) return null;
    const file = files.get(pathname === '/' ? '/index.html' : pathname);
    if (file) return file;
    return path.posix.extname(pathname) === '' ? index : null;
  };
}
