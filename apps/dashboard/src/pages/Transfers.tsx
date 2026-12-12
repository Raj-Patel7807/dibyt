import { useState } from 'react';
import { Link, useParams, useSearchParams } from 'react-router';
import type { Command, Transfer } from '../api';
import { useApi } from '../auth';
import { Badge, Confirm, LoadMore, Loaded, PageTitle, Presence, Progress, type Tone } from '../components';
import {
  COMMAND_TERMINAL_STATES,
  availableCommands,
  isCommandConfirmed,
  type CommandState,
  type CommandType,
} from '../contracts';
import { dateTime, formatBytes, percent, relativeTime, shortId } from '../format';
import { useLoad, usePaged } from '../hooks';
import { TRANSFER_TONE, direction, useNames, type Direction } from '../lookups';

const TABS: { key: 'all' | Direction; label: string }[] = [
  { key: 'all', label: 'All' },
  { key: 'incoming', label: 'Incoming' },
  { key: 'outgoing', label: 'Outgoing' },
];

export function Transfers() {
  const api = useApi();
  const names = useNames();
  const list = usePaged(api.transfers, 5_000);
  const [params, setParams] = useSearchParams();
  const tab = (params.get('view') ?? 'all') as 'all' | Direction;
  const mine = new Set(names.devices.map((d) => d.id));
  const shown = (rows: Transfer[]) =>
    tab === 'all' ? rows : rows.filter((t) => [tab, 'local'].includes(direction(t, mine)));

  return (
    <>
      <PageTitle title="Transfers" />
      <div role="tablist" aria-label="Direction" className="tabs">
        {TABS.map((t) => (
          <button
            key={t.key}
            type="button"
            role="tab"
            aria-selected={tab === t.key}
            onClick={() => setParams(t.key === 'all' ? {} : { view: t.key })}
          >
            {t.label}
          </button>
        ))}
      </div>
      <Loaded
        load={list}
        isEmpty={(rows) => shown(rows).length === 0}
        empty={<p>No transfers here yet. Transfers appear when a linked agent downloads a collection.</p>}
      >
        {(rows) => (
          <table>
            <caption className="sr-only">Transfers</caption>
            <thead>
              <tr>
                <th scope="col">Collection</th>
                <th scope="col">State</th>
                <th scope="col">Progress</th>
                <th scope="col">From → to</th>
                <th scope="col">Updated</th>
              </tr>
            </thead>
            <tbody>
              {shown(rows).map((t) => (
                <tr key={t.id}>
                  <td data-label="Collection">
                    <Link to={`/transfers/${t.id}`}>{names.collectionName(t.collection_id)}</Link>
                  </td>
                  <td data-label="State">
                    <Badge tone={TRANSFER_TONE[t.state]}>{t.state}</Badge>
                  </td>
                  <td data-label="Progress">
                    <Progress value={percent(t.bytes_verified, t.bytes_total)} label={`Progress of ${shortId(t.id)}`} />
                    <span className="small muted">{percent(t.bytes_verified, t.bytes_total)}%</span>
                  </td>
                  <td data-label="From → to">
                    {names.deviceName(t.source_device_id)} → {names.deviceName(t.destination_device_id)}
                  </td>
                  <td data-label="Updated">{relativeTime(t.updated_at)}</td>
                </tr>
              ))}
            </tbody>
          </table>
        )}
      </Loaded>
      <LoadMore more={list.more} loading={list.loadingMore} onClick={list.loadMore} />
    </>
  );
}

const COMMAND_TEXT: Record<CommandType, { label: string; message: string; danger?: boolean }> = {
  pause: { label: 'Pause', message: 'The receiving agent stops the download and keeps every verified block.' },
  resume: { label: 'Resume', message: 'The receiving agent continues the download from its last verified block.' },
  retry: { label: 'Retry', message: 'The receiving agent tries the failed download again, keeping verified blocks.' },
  cancel: {
    label: 'Cancel',
    message: 'The receiving agent stops the download and deletes partial files. Finished files stay. A canceled transfer cannot be resumed.',
    danger: true,
  },
};

const COMMAND_STATE: Record<CommandState, { label: string; tone: Tone }> = {
  pending: { label: 'Waiting for the device', tone: 'info' },
  delivered: { label: 'Delivered, not confirmed yet', tone: 'info' },
  acknowledged: { label: 'Confirmed by the agent', tone: 'ok' },
  completed: { label: 'Done', tone: 'ok' },
  failed: { label: 'Failed', tone: 'bad' },
  rejected: { label: 'Refused by the agent', tone: 'bad' },
  expired: { label: 'Expired', tone: 'muted' },
};

export function TransferDetail() {
  const { id = '' } = useParams();
  const api = useApi();
  const names = useNames();
  const transfer = useLoad(() => api.transfer(id), [api, id], 3_000);
  const commands = useLoad(() => api.commands(id), [api, id], 3_000);
  const [asking, setAsking] = useState<CommandType | null>(null);
  const [sent, setSent] = useState<string | null>(null);

  return (
    <Loaded load={transfer} isEmpty={() => false}>
      {(t) => {
        const open = (commands.data?.items ?? []).find((c) => !COMMAND_TERMINAL_STATES.includes(c.state));
        const receiver = names.device(t.destination_device_id);
        const sender = names.device(t.source_device_id);
        const allowed = availableCommands(t.state);
        return (
          <>
            <PageTitle title={names.collectionName(t.collection_id)} />
            <p>
              <Link to="/transfers">← All transfers</Link>
            </p>
            <section className="card">
              <p>
                <Badge tone={TRANSFER_TONE[t.state]}>{t.state}</Badge>{' '}
                <span className="small muted">reported by the agent {relativeTime(t.reported_at ?? t.updated_at)}</span>
              </p>
              <Progress value={percent(t.bytes_verified, t.bytes_total)} label="Verified bytes" />
              <p>
                {formatBytes(t.bytes_verified)} of {formatBytes(t.bytes_total)} verified · {t.files_verified} of {t.files_total}{' '}
                files
              </p>
              {t.error && (
                <p className="banner error" role="status">
                  Error: {t.error.code}
                </p>
              )}
            </section>

            <section className="card" aria-labelledby="controls">
              <h2 id="controls">Controls</h2>
              {receiver?.revoked_at ? (
                <p className="muted">The receiving device was revoked, so it cannot take commands.</p>
              ) : allowed.length === 0 ? (
                <p className="muted">No commands apply to a {t.state} transfer.</p>
              ) : (
                <>
                  {receiver && !receiver.online && (
                    <p className="banner warn" role="status">
                      {receiver.name} is offline. A command waits until it connects and expires after 10 minutes.
                    </p>
                  )}
                  {open && (
                    <p className="small muted" role="status">
                      Waiting for the agent to answer the {open.type} command before sending another.
                    </p>
                  )}
                  <div className="actions">
                    {allowed.map((type) => (
                      <button
                        key={type}
                        type="button"
                        className={COMMAND_TEXT[type].danger ? 'danger' : ''}
                        disabled={open !== undefined}
                        onClick={() => setAsking(type)}
                      >
                        {COMMAND_TEXT[type].label}
                      </button>
                    ))}
                  </div>
                </>
              )}
              {sent && (
                <p className="small" role="status">
                  {sent}
                </p>
              )}
            </section>

            <section className="card">
              <h2>Commands</h2>
              <Loaded load={commands} isEmpty={(p) => p.items.length === 0} empty={<p className="muted">No commands sent yet.</p>}>
                {(page) => <CommandList commands={page.items} />}
              </Loaded>
            </section>

            <dl className="card facts">
              <dt>From</dt>
              <dd>
                {names.deviceName(t.source_device_id)}
                {sender && <> <Presence online={sender.online} lastSeen={sender.last_seen_at} revoked={sender.revoked_at !== null} /></>}
              </dd>
              <dt>To</dt>
              <dd>
                {names.deviceName(t.destination_device_id)}
                {receiver && <> <Presence online={receiver.online} lastSeen={receiver.last_seen_at} revoked={receiver.revoked_at !== null} /></>}
              </dd>
              <dt>Started</dt>
              <dd>{dateTime(t.created_at)}</dd>
              <dt>Through a share link</dt>
              <dd>{t.share_id ? 'Yes' : 'No'}</dd>
              <dt>Transfer ID</dt>
              <dd>
                <code>{t.id}</code>
              </dd>
            </dl>

            {asking && (
              <Confirm
                title={`${COMMAND_TEXT[asking].label} this transfer?`}
                message={
                  <p>
                    {COMMAND_TEXT[asking].message} The command is only done when the agent confirms it.
                  </p>
                }
                confirmLabel={COMMAND_TEXT[asking].label}
                danger={COMMAND_TEXT[asking].danger}
                onConfirm={async () => {
                  const command = await api.sendCommand(t.id, asking);
                  setSent(`${COMMAND_TEXT[asking].label} sent. ${COMMAND_STATE[command.state].label}.`);
                  commands.reload();
                }}
                onClose={() => setAsking(null)}
              />
            )}
          </>
        );
      }}
    </Loaded>
  );
}

function CommandList({ commands }: { commands: Command[] }) {
  return (
    <ul className="rows">
      {commands.map((c) => {
        const state = COMMAND_STATE[c.state];
        return (
          <li key={c.id}>
            <strong>{c.type}</strong>
            <Badge tone={state.tone}>{state.label}</Badge>
            {!isCommandConfirmed(c.state) && !COMMAND_TERMINAL_STATES.includes(c.state) && (
              <span className="small muted">not confirmed yet</span>
            )}
            {c.result?.message && <span className="small">{c.result.message}</span>}
            <span className="small muted">sent {relativeTime(c.created_at)}</span>
          </li>
        );
      })}
    </ul>
  );
}
