import { Link } from 'react-router';
import { useApi } from '../auth';
import { LoadMore, Loaded, PageTitle } from '../components';
import { dateTime, relativeTime, shortId } from '../format';
import { useLoad, usePaged } from '../hooks';
import { useNames } from '../lookups';

const EVENT_TEXT: Record<string, string> = {
  'device.online': 'Device came online',
  'device.offline': 'Device went offline',
  'collection.published': 'Collection published',
  'collection.unpublished': 'Collection unpublished',
  'transfer.created': 'Transfer started',
  'transfer.state_changed': 'Transfer changed state',
  'transfer.progress': 'Transfer progress',
  'command.state_changed': 'Command changed state',
};

export function Activity() {
  const api = useApi();
  const names = useNames();
  const events = usePaged(api.events, 10_000);
  const audit = useLoad(() => api.audit(), [api], 30_000);

  return (
    <>
      <PageTitle title="Activity" />
      <section className="card" aria-labelledby="events">
        <h2 id="events">Agent activity</h2>
        <Loaded load={events} empty={<p className="muted">No activity yet. Linked agents report events here.</p>}>
          {(rows) => (
            <ul className="rows">
              {rows.map((e) => (
                <li key={e.id}>
                  <span>{EVENT_TEXT[e.type] ?? e.type}</span>
                  <span className="small muted">{names.deviceName(e.device_id)}</span>
                  {e.transfer_id && <Link to={`/transfers/${e.transfer_id}`}>{shortId(e.transfer_id)}</Link>}
                  {e.collection_id && !e.transfer_id && (
                    <Link to={`/collections/${e.collection_id}`}>{names.collectionName(e.collection_id)}</Link>
                  )}
                  <time className="small muted" dateTime={e.occurred_at} title={dateTime(e.occurred_at)}>
                    {relativeTime(e.occurred_at)}
                  </time>
                </li>
              ))}
            </ul>
          )}
        </Loaded>
        <LoadMore more={events.more} loading={events.loadingMore} onClick={events.loadMore} />
      </section>

      <section className="card" aria-labelledby="audit">
        <h2 id="audit">Security log</h2>
        <p className="small muted">Sign-ins, device changes, publishes, share links and commands for this account (latest 100).</p>
        <Loaded load={audit} isEmpty={(a) => a.items.length === 0} empty={<p className="muted">Nothing recorded yet.</p>}>
          {(a) => (
            <table>
              <thead>
                <tr>
                  <th scope="col">Action</th>
                  <th scope="col">Target</th>
                  <th scope="col">Time</th>
                </tr>
              </thead>
              <tbody>
                {a.items.map((row, index) => (
                  <tr key={`${row.created_at}-${index}`}>
                    <td data-label="Action">
                      <code>{row.action}</code>
                    </td>
                    <td data-label="Target">{row.target_id ? shortId(row.target_id) : '—'}</td>
                    <td data-label="Time">{dateTime(row.created_at)}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}
        </Loaded>
      </section>
    </>
  );
}
