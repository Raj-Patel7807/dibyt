// @vitest-environment node
import { readFileSync } from 'node:fs';
import { describe, expect, it } from 'vitest';
import {
  API_BASE_PATH,
  COMMAND_APPLIES_TO,
  COMMAND_STATES,
  COMMAND_TERMINAL_STATES,
  COMMAND_TYPES,
  CONTRACT_VERSION,
  TRANSFER_STATES,
  TRANSFER_TRANSITIONS,
  availableCommands,
  isCommandConfirmed,
} from './contracts';

const contract = JSON.parse(
  readFileSync(new URL('../../../contracts/v1/contract.json', import.meta.url), 'utf8'),
);

describe('contract v1 mirror', () => {
  it('matches version and base path', () => {
    expect(CONTRACT_VERSION).toBe(contract.contract_version);
    expect(API_BASE_PATH).toBe(contract.api_base_path);
  });

  it('matches transfer states and transitions', () => {
    expect([...TRANSFER_STATES]).toEqual(contract.transfer_states);
    expect(TRANSFER_TRANSITIONS).toEqual(contract.transfer_transitions);
  });

  it('matches command types, applicability, and states', () => {
    expect([...COMMAND_TYPES]).toEqual(contract.command_types);
    expect(COMMAND_APPLIES_TO).toEqual(contract.command_applies_to);
    expect([...COMMAND_STATES]).toEqual(contract.command_states);
    expect([...COMMAND_TERMINAL_STATES]).toEqual(contract.command_terminal_states);
  });

  it('offers only applicable commands', () => {
    expect(availableCommands('transferring')).toEqual(['pause', 'cancel']);
    expect(availableCommands('paused')).toEqual(['resume', 'cancel']);
    expect(availableCommands('completed')).toEqual([]);
  });

  it('treats pending and delivered commands as unconfirmed', () => {
    expect(isCommandConfirmed('pending')).toBe(false);
    expect(isCommandConfirmed('delivered')).toBe(false);
    expect(isCommandConfirmed('acknowledged')).toBe(true);
  });
});
