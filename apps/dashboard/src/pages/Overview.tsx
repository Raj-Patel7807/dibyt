import { Link } from 'react-router';
import type { Page } from '../contracts';
import { useApi } from '../auth';
import { Badge, Loaded, PageTitle, Presence, Progress } from '../components';
import { formatBytes, percent, relativeTime } from '../format';
import { useLoad } from '../hooks';
import { TRANSFER_TONE, shareStatus, useNames } from '../lookups';

const ACTIVE = new Set(['queued', 'connecting', 'transferring', 'verifying', 'paused']);

/** A count from the first page of a list; "50+" when the cloud has more. */
function count<T>(page: Page<T>, keep: (item: T) => boolean = () => true): string {
  const n = page.items.filter(keep).length;
  return page.next_cursor ? `${n}+` : String(n);
}

export function Overview() {
  const api = useApi();
  const names = useNames();
  const data = useLoad(
    async () => {
      const [devices, collections, shares, transfers] = await Promise.all([
        api.devices(),
        api.collections(),
        api.shares(),
        api.transfers(),
      ]);
      return { devices, collections, shares, transfers };
    },
    [api],
    10_000,
  );

  return (
    <>
      <PageTitle title="Overview" />
      <Loaded load={data} isEmpty={() => false}>
        {({ devices, collections, shares, transfers }) => (
          <>
            <section aria-label="Summary" className="stats">
              <Stat label="Devices online" value={`${count(devices, (d) => d.online)} of ${count(devices, (d) => !d.revoked_at)}`} to="/devices" />
              <Stat label="Published collections" value={count(collections, (c) => c.published)} to="/collections" />
              <Stat label="Active share links" value={count(shares, (s) => shareStatus(s).active)} to="/shares" />
              <Stat label="Transfers in progress" value={count(transfers, (t) => ACTIVE.has(t.state))} to="/transfers" />
            </section>

            {devices.items.length === 0 && (
              <section className="card">
                <h2>Get started</h2>
                <ol>
                  <li>
                    Add a device on the <Link to="/devices">Devices</Link> page and link the agent with{' '}
                    <code>dibyt cloud link</code>.
                  </li>
                  <li>
                    Publish files on that machine with <code>dibyt publish</code>. Publishing only happens there.
                  </li>
                  <li>Create a share link for the collection and send it to the receiver.</li>
                </ol>
              </section>
            )}

            <section className="card">
              <h2>Recent transfers</h2>
              {transfers.items.length === 0 ? (
                <p className="muted">No transfers yet.</p>
              ) : (
                <ul className="rows">
                  {transfers.items.slice(0, 5).map((t) => (
                    <li key={t.id}>
                      <Link to={`/transfers/${t.id}`}>{names.collectionName(t.collection_id)}</Link>
                      <Badge tone={TRANSFER_TONE[t.state]}>{t.state}</Badge>
                      <Progress value={percent(t.bytes_verified, t.bytes_total)} label="Verified bytes" />
                      <span className="small muted">
                        {formatBytes(t.bytes_verified)} of {formatBytes(t.bytes_total)} · {relativeTime(t.updated_at)}
                      </span>
                    </li>
                  ))}
                </ul>
              )}
            </section>

            <section className="card">
              <h2>Devices</h2>
              {devices.items.length === 0 ? (
                <p className="muted">No devices yet.</p>
              ) : (
                <ul className="rows">
                  {devices.items.slice(0, 5).map((d) => (
                    <li key={d.id}>
                      <span>{d.name}</span>
                      <Presence online={d.online} lastSeen={d.last_seen_at} revoked={d.revoked_at !== null} />
                    </li>
                  ))}
                </ul>
              )}
            </section>
          </>
        )}
      </Loaded>
    </>
  );
}

function Stat({ label, value, to }: { label: string; value: string; to: string }) {
  return (
    <Link to={to} className="stat card">
      <span className="small muted">{label}</span>
      <strong>{value}</strong>
    </Link>
  );
}
