// Contract v1 mirror for the dashboard. Canonical source: contracts/v1/contract.json.
// contracts.test.ts fails if this file drifts from it.

export const CONTRACT_VERSION = 1;
export const API_BASE_PATH = '/api/v1';

export const TRANSFER_STATES = [
  'queued',
  'connecting',
  'transferring',
  'verifying',
  'paused',
  'completed',
  'failed',
  'canceled',
] as const;
export type TransferState = (typeof TRANSFER_STATES)[number];

export const TRANSFER_TRANSITIONS: Record<TransferState, readonly TransferState[]> = {
  queued: ['connecting', 'paused', 'canceled'],
  connecting: ['transferring', 'paused', 'failed', 'canceled'],
  transferring: ['connecting', 'verifying', 'paused', 'failed', 'canceled'],
  verifying: ['completed', 'failed', 'canceled'],
  paused: ['queued', 'canceled'],
  completed: [],
  failed: ['queued', 'canceled'],
  canceled: [],
};

export const COMMAND_TYPES = ['pause', 'resume', 'cancel', 'retry'] as const;
export type CommandType = (typeof COMMAND_TYPES)[number];

export const COMMAND_APPLIES_TO: Record<CommandType, readonly TransferState[]> = {
  pause: ['queued', 'connecting', 'transferring'],
  resume: ['paused'],
  cancel: ['queued', 'connecting', 'transferring', 'verifying', 'paused', 'failed'],
  retry: ['failed'],
};

export const COMMAND_STATES = [
  'pending',
  'delivered',
  'acknowledged',
  'completed',
  'failed',
  'rejected',
  'expired',
] as const;
export type CommandState = (typeof COMMAND_STATES)[number];

export const COMMAND_TERMINAL_STATES: readonly CommandState[] = [
  'completed',
  'failed',
  'rejected',
  'expired',
];

/** Commands the dashboard may offer for a transfer in the given state. */
export function availableCommands(state: TransferState): CommandType[] {
  return COMMAND_TYPES.filter((type) => COMMAND_APPLIES_TO[type].includes(state));
}

/** A command is only "confirmed" once the agent has acknowledged it. */
export function isCommandConfirmed(state: CommandState): boolean {
  return state === 'acknowledged' || state === 'completed';
}

export interface ApiError {
  error: { code: string; message: string; request_id?: string };
}

export interface Page<T> {
  items: T[];
  next_cursor: string | null;
}
