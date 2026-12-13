// IDs follow contract v1: <prefix>_<26-char Crockford base32 ULID>, time-ordered.
import { randomBytes } from 'node:crypto';

const ALPHABET = '0123456789ABCDEFGHJKMNPQRSTVWXYZ';

export const PREFIX = {
  account: 'acc',
  device: 'dev',
  collection: 'col',
  manifest: 'man',
  share: 'shr',
  transfer: 'trf',
  event: 'evt',
  command: 'cmd',
} as const;

export type IdKind = keyof typeof PREFIX;

export function newId(kind: IdKind, now: number = Date.now()): string {
  let time = '';
  let t = now;
  for (let i = 0; i < 10; i++) {
    time = ALPHABET[t % 32] + time;
    t = Math.floor(t / 32);
  }
  const rand = randomBytes(16);
  let tail = '';
  for (let i = 0; i < 16; i++) {
    tail += ALPHABET[rand[i] % 32];
  }
  return `${PREFIX[kind]}_${time}${tail}`;
}

export function isId(kind: IdKind, value: unknown): value is string {
  return typeof value === 'string' && new RegExp(`^${PREFIX[kind]}_[0-9A-HJKMNP-TV-Z]{26}$`).test(value);
}
