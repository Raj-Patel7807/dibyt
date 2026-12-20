import { Link } from 'react-router';
import type { ActivityEvent } from '../api';
import { useApi } from '../auth';
import { LoadMore, Loaded, PageTitle } from '../components';
import { dateTime, relativeTime, shortId } from '../format';
import { useLoad, usePaged } from '../hooks';
import { Icon, type IconName } from '../icons';
import { useNames } from '../lookups';

const EVENT_TEXT: Record<string, string> = {
  'device.online': 'Agent started',
  'device.offline': 'Agent stopped',
  'collection.published': 'Collection published',
  'collection.unpublished': 'Collection unpublished',
  'transfer.created': 'Transfer started',
  'transfer.progress': 'Files received',
};

function eventText(e: ActivityEvent): string {
  if (e.type === 'transfer.state_changed') return `Transfer is ${e.data.state ?? 'in a new state'}`;
  if (e.type === 'command.state_changed') return `Command ${e.data.state ?? 'changed state'}`;
  return EVENT_TEXT[e.type] ?? e.type;
}

function eventIcon(type: string): IconName {
  if (type.startsWith('device')) return 'devices';
  if (type.startsWith('collection')) return 'collections';
  return type.startsWith('command') ? 'settings' : 'transfers';
}

const AUDIT_TEXT: Record<string, string> = {
  'account.registered': 'Account created',
  'auth.login': 'Signed in',
  'auth.login_failed': 'Failed sign-in',
  'auth.logout': 'Signed out',
  'auth.refresh_reuse_detected': 'Session ended: its token was used twice',
  'device.registered': 'Device added',
  'device.credential_rotated': 'Device credential replaced',
  'device.revoked': 'Device revoked',
  'collection.published': 'Collection published',
  'collection.updated': 'Collection updated',
  'collection.unpublished': 'Collection unpublished',
  'share.created': 'Share link created',
  'share.revoked': 'Share link revoked',
  'share.redeemed': 'Share link used for a download',
};

/** "command.pause" reads as "Command: pause"; unknown actions are shown as they are. */
function auditText(action: string): string {
  return AUDIT_TEXT[action] ?? (action.startsWith('command.') ? `Command: ${action.slice(8)}` : action);
}

export function Activity() {
  const api = useApi();
  const names = useNames();
  const events = usePaged(api.events, 10_000);
  const audit = useLoad(() => api.audit(), [api], 30_000);

  return (
    <>
      <PageTitle title="Activity" lead="What your agents reported, and what happened on this account." />
      <div className="columns even">
        <section className="panel" aria-labelledby="events">
          <div className="panel-head">
            <h2 id="events">Agents</h2>
          </div>
          <Loaded load={events} empty={<p className="muted pad">No activity yet. Linked agents report events here.</p>}>
            {(rows) => (
              <ul className="rows timeline">
                {rows.map((e) => (
                  <li key={e.id}>
                    <Icon name={eventIcon(e.type)} size={18} />
                    <div className="grow">
                      {eventText(e)}
                      <div className="small muted">
                        {names.deviceName(e.device_id)}
                        {e.collection_id && `, ${names.collectionName(e.collection_id)}`}
                        {e.transfer_id && (
                          <>
                            , <Link to={`/transfers/${e.transfer_id}`}>open transfer</Link>
                          </>
                        )}
                      </div>
                    </div>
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

        <section className="panel" aria-labelledby="audit">
          <div className="panel-head">
            <h2 id="audit">Security log</h2>
            <span className="small muted">Latest 100</span>
          </div>
          <Loaded load={audit} isEmpty={(a) => a.items.length === 0} empty={<p className="muted pad">Nothing recorded yet.</p>}>
            {(a) => (
              <ul className="rows timeline">
                {a.items.map((row, index) => (
                  <li key={`${row.created_at}-${index}`}>
                    <div className="grow">
                      {auditText(row.action)}
                      {row.target_id && (
                        <div className="small muted">
                          <code>{shortId(row.target_id)}</code>
                        </div>
                      )}
                    </div>
                    <time className="small muted" dateTime={row.created_at} title={dateTime(row.created_at)}>
                      {relativeTime(row.created_at)}
                    </time>
                  </li>
                ))}
              </ul>
            )}
          </Loaded>
        </section>
      </div>
    </>
  );
}
