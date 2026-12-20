import { Link } from 'react-router';
import type { Collection, Device, Share, Transfer } from '../api';
import { useApi } from '../auth';
import { ProgressText, TransferBlocks } from '../blocks';
import { Badge, Loaded, PageTitle, Presence } from '../components';
import { formatBytes, relativeTime } from '../format';
import { useLoad } from '../hooks';
import { Icon } from '../icons';
import { TRANSFER_TONE, shareStatus, useNames } from '../lookups';

const ACTIVE = new Set(['queued', 'connecting', 'transferring', 'verifying', 'paused']);

export function Overview() {
  const api = useApi();
  const data = useLoad(
    async () => {
      const [devices, collections, shares, transfers] = await Promise.all([
        api.allDevices(),
        api.allCollections(),
        api.allShares(),
        api.transfers(),
      ]);
      return { devices, collections, shares, transfers: transfers.items, moreTransfers: transfers.next_cursor !== null };
    },
    [api],
    10_000,
  );

  return (
    <>
      <PageTitle title="Overview" />
      <Loaded load={data} isEmpty={() => false}>
        {({ devices, collections, shares, transfers, moreTransfers }) => {
          const linked = devices.filter((d) => !d.revoked_at);
          const active = transfers.filter((t) => ACTIVE.has(t.state)).length;
          return (
            <>
              <section aria-label="Summary" className="figures">
                <Figure label="Devices online" value={`${linked.filter((d) => d.online).length} of ${linked.length}`} to="/devices" />
                <Figure label="Published collections" value={String(collections.filter((c) => c.published).length)} to="/collections" />
                <Figure label="Active share links" value={String(shares.filter((s) => shareStatus(s).active).length)} to="/shares" />
                <Figure label="Transfers in progress" value={`${active}${moreTransfers && active > 0 ? '+' : ''}`} to="/transfers" />
              </section>
              <Setup devices={linked} collections={collections} shares={shares} />
              <div className="columns">
                <RecentTransfers transfers={transfers} />
                <section className="panel" aria-labelledby="devices">
                  <div className="panel-head">
                    <h2 id="devices">Devices</h2>
                    <Link to="/devices">All devices</Link>
                  </div>
                  {linked.length === 0 ? (
                    <p className="muted pad">No devices yet.</p>
                  ) : (
                    <ul className="rows">
                      {linked.slice(0, 6).map((d) => (
                        <li key={d.id}>
                          <span className="grow">{d.name}</span>
                          <Presence online={d.online} lastSeen={d.last_seen_at} />
                        </li>
                      ))}
                    </ul>
                  )}
                </section>
              </div>
            </>
          );
        }}
      </Loaded>
    </>
  );
}

function Figure({ label, value, to }: { label: string; value: string; to: string }) {
  return (
    <Link to={to}>
      <span>{label}</span>
      <strong>{value}</strong>
    </Link>
  );
}

function RecentTransfers({ transfers }: { transfers: Transfer[] }) {
  const names = useNames();
  return (
    <section className="panel" aria-labelledby="recent">
      <div className="panel-head">
        <h2 id="recent">Recent transfers</h2>
        <Link to="/transfers">All transfers</Link>
      </div>
      {transfers.length === 0 ? (
        <p className="muted pad">None yet. A transfer appears here when a linked device downloads a collection.</p>
      ) : (
        <ul className="rows">
          {transfers.slice(0, 6).map((t) => (
            <li key={t.id} className="transfer-row">
              <Link to={`/transfers/${t.id}`} className="grow strong">
                {names.collectionName(t.collection_id)}
              </Link>
              <Badge tone={TRANSFER_TONE[t.state]}>{t.state}</Badge>
              <TransferBlocks transfer={t} cells={32} label={`Progress of ${names.collectionName(t.collection_id)}`} />
              <span className="small muted">
                {ACTIVE.has(t.state) ? <ProgressText transfer={t} /> : `${formatBytes(t.bytes_total)}, ${relativeTime(t.updated_at)}`}
              </span>
            </li>
          ))}
        </ul>
      )}
    </section>
  );
}

/** First-run steps, ticked from the account's real data. Hidden once all are done. */
function Setup({ devices, collections, shares }: { devices: Device[]; collections: Collection[]; shares: Share[] }) {
  const steps = [
    {
      done: devices.length > 0,
      title: 'Add a device',
      help: (
        <>
          <Link to="/devices">Add the machine</Link> that holds the files. You get a credential for its agent.
        </>
      ),
    },
    {
      done: devices.some((d) => d.last_seen_at),
      title: 'Link its agent',
      help: (
        <>
          Run <code>dibyt cloud link</code> on that machine, then restart <code>dibyt-server</code>.
        </>
      ),
    },
    {
      done: collections.length > 0,
      title: 'Publish a folder',
      help: (
        <>
          Run <code>dibyt publish</code> there. The <Link to="/collections">Collections</Link> page prepares the command.
        </>
      ),
    },
    {
      done: shares.length > 0,
      title: 'Create a share link',
      help: <>Open the collection, create a link and send it to the receiver.</>,
    },
  ];
  if (steps.every((s) => s.done)) return null;
  const next = steps.findIndex((s) => !s.done);
  return (
    <section className="panel setup" aria-labelledby="setup">
      <div className="panel-head">
        <h2 id="setup">Set up your first share</h2>
        <span className="small muted">
          {steps.filter((s) => s.done).length} of {steps.length} done
        </span>
      </div>
      <ol>
        {steps.map((s, i) => (
          <li key={s.title} className={s.done ? 'done' : i === next ? 'next' : undefined}>
            <span className="step-mark">{s.done ? <Icon name="check" size={16} /> : i + 1}</span>
            <div>
              <strong>{s.title}</strong>
              {s.done ? <span className="sr-only"> (done)</span> : <p>{s.help}</p>}
            </div>
          </li>
        ))}
      </ol>
    </section>
  );
}
