import { useState } from 'react';
import { Link, useParams, useSearchParams } from 'react-router';
import type { Command, Transfer } from '../api';
import { useApi } from '../auth';
import { ProgressText, TransferBlocks } from '../blocks';
import { Badge, Confirm, CopyButton, Empty, ErrorBox, LoadMore, Loaded, PageTitle, Presence, type Tone } from '../components';
import {
  COMMAND_TERMINAL_STATES,
  availableCommands,
  isCommandConfirmed,
  type CommandState,
  type CommandType,
} from '../contracts';
import { dateTime, formatBytes, plural, relativeTime, shortId } from '../format';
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
    tab === 'all'
      ? rows
      : rows.filter((t) => [tab, 'local'].includes(direction(t.destination_device_id, names.sourceId(t), mine)));

  return (
    <>
      <PageTitle title="Transfers" lead="Downloads run by your devices, as their agents report them." />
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
        empty={
          <Empty title="No transfers here yet">
            <p>
              A transfer appears when a linked device runs <code>dibyt fetch</code>.
            </p>
          </Empty>
        }
      >
        {(rows) => (
          <div className="panel">
            <table>
              <caption className="sr-only">Transfers</caption>
              <thead>
                <tr>
                  <th scope="col">Collection</th>
                  <th scope="col">State</th>
                  <th scope="col" className="wide">
                    Progress
                  </th>
                  <th scope="col">From</th>
                  <th scope="col">To</th>
                  <th scope="col">Updated</th>
                </tr>
              </thead>
              <tbody>
                {shown(rows).map((t) => (
                  <tr key={t.id}>
                    <td data-label="Collection">
                      <Link to={`/transfers/${t.id}`} className="strong">
                        {names.collectionName(t.collection_id)}
                      </Link>
                    </td>
                    <td data-label="State">
                      <Badge tone={TRANSFER_TONE[t.state]}>{t.state}</Badge>
                    </td>
                    <td data-label="Progress">
                      <TransferBlocks transfer={t} label={`Progress of ${shortId(t.id)}`} />
                      <span className="small muted">
                        <ProgressText transfer={t} brief />
                      </span>
                    </td>
                    <td data-label="From">{names.sourceName(t)}</td>
                    <td data-label="To">{names.deviceName(t.destination_device_id)}</td>
                    <td data-label="Updated" title={dateTime(t.reported_at ?? t.updated_at)}>
                      {relativeTime(t.reported_at ?? t.updated_at)}
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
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
    message:
      'The receiving agent stops the download and deletes partial files. Finished files stay. A canceled transfer cannot be resumed.',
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

const ERROR_TEXT: Record<string, string> = {
  network_error: 'The connection to the publisher was lost. Stored blocks are kept; retry when the publisher is online.',
  source_mutated: 'The files changed on the publishing device, or the collection was published again. Start a new download.',
  storage_error: 'The receiving device could not write the files. Check its free disk space and folder permissions.',
  integrity_mismatch: 'A file did not match its SHA-256 checksum and was not kept.',
  unauthorized: 'The publisher did not accept the access token or download grant.',
  conflict: 'A file with the same name already exists in the destination folder.',
};

export function TransferDetail() {
  const { id = '' } = useParams();
  const api = useApi();
  const names = useNames();
  const transfer = useLoad(() => api.transfer(id), [api, id], 3_000);
  const commands = useLoad(() => api.commands(id), [api, id], 3_000);
  const [asking, setAsking] = useState<CommandType | null>(null);
  const [sent, setSent] = useState<Command | null>(null);

  return (
    <Loaded load={transfer} isEmpty={() => false}>
      {(t) => {
        const open = (commands.data?.items ?? []).find((c) => !COMMAND_TERMINAL_STATES.includes(c.state));
        const receiver = names.device(t.destination_device_id);
        const sender = names.device(names.sourceId(t));
        const allowed = availableCommands(t.state);
        return (
          <>
            <PageTitle
              title={names.collectionName(t.collection_id)}
              back={['/transfers', 'Transfers']}
              lead={`${plural(t.files_total, 'file')}, ${formatBytes(t.bytes_total)}, from ${names.sourceName(t)} to ${names.deviceName(t.destination_device_id)}`}
            />
            <section className="panel pad" aria-label="Progress">
              <div className="map-head">
                <Badge tone={TRANSFER_TONE[t.state]}>{t.state}</Badge>
                <ProgressText transfer={t} />
                <span className="small muted push">reported {relativeTime(t.reported_at ?? t.updated_at)}</span>
              </div>
              <TransferBlocks transfer={t} cells={240} label="Stored on the receiving device" />
              <ul className="legend small">
                <li>
                  <i className="v" /> {formatBytes(t.bytes_verified)} in {t.files_verified} of {plural(t.files_total, 'file')}{' '}
                  checked and complete
                </li>
                <li>
                  <i className="s" /> {formatBytes(Math.max(0, (t.bytes_durable ?? t.bytes_verified) - t.bytes_verified))} stored
                  for unfinished files
                </li>
                <li>
                  <i /> still missing
                </li>
              </ul>
              {t.error && <ErrorBox error={new Error(ERROR_TEXT[t.error.code] ?? `The agent reported: ${t.error.code}`)} />}
            </section>

            <div className="columns">
              <div>
                <section className="panel pad" aria-labelledby="controls">
                  <h2 id="controls">Controls</h2>
                  {receiver?.revoked_at ? (
                    <p className="muted">The receiving device was revoked, so it cannot take commands.</p>
                  ) : allowed.length === 0 ? (
                    <p className="muted">No commands apply to a {t.state} transfer.</p>
                  ) : (
                    <>
                      {receiver && !receiver.online && (
                        <p className="notice warn" role="status">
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
                      {COMMAND_TEXT[sent.type].label} sent. {COMMAND_STATE[(commands.data?.items.find((c) => c.id === sent.id) ?? sent).state].label}.
                    </p>
                  )}
                </section>

                <section className="panel" aria-labelledby="commands">
                  <div className="panel-head">
                    <h2 id="commands">Commands</h2>
                  </div>
                  <Loaded
                    load={commands}
                    isEmpty={(p) => p.items.length === 0}
                    empty={<p className="muted pad">No commands sent yet.</p>}
                  >
                    {(page) => <CommandList commands={page.items} />}
                  </Loaded>
                </section>
              </div>
              <section className="panel" aria-labelledby="about">
                <div className="panel-head">
                  <h2 id="about">Details</h2>
                </div>
                <dl className="facts pad">
                  <dt>From</dt>
                  <dd>
                    {names.sourceName(t)}
                    {sender && (
                      <>
                        {' '}
                        <Presence online={sender.online} lastSeen={sender.last_seen_at} revoked={sender.revoked_at !== null} />
                      </>
                    )}
                  </dd>
                  <dt>To</dt>
                  <dd>
                    {names.deviceName(t.destination_device_id)}
                    {receiver && (
                      <>
                        {' '}
                        <Presence
                          online={receiver.online}
                          lastSeen={receiver.last_seen_at}
                          revoked={receiver.revoked_at !== null}
                        />
                      </>
                    )}
                  </dd>
                  <dt>Started</dt>
                  <dd>{dateTime(t.created_at)}</dd>
                  <dt>Transfer ID</dt>
                  <dd className="with-copy">
                    <code>{t.id}</code>
                    <CopyButton text={t.id} label="Copy ID" iconOnly />
                  </dd>
                </dl>
              </section>
            </div>

            {asking && (
              <Confirm
                title={`${COMMAND_TEXT[asking].label} this transfer?`}
                message={<p>{COMMAND_TEXT[asking].message} The command is only done when the agent confirms it.</p>}
                confirmLabel={COMMAND_TEXT[asking].label}
                danger={COMMAND_TEXT[asking].danger}
                onConfirm={async () => {
                  const command = await api.sendCommand(t.id, asking);
                  setSent(command);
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
