import { useState, type FormEvent } from 'react';
import { Link, useParams } from 'react-router';
import type { Collection, NewShare, Share } from '../api';
import { useApi } from '../auth';
import { Badge, Confirm, CopyButton, LoadMore, Loaded, PageTitle, Presence } from '../components';
import { dateTime, formatBytes } from '../format';
import { useLoad, usePaged } from '../hooks';
import { shareStatus, sourceState } from '../lookups';
import { ShareTable } from './Shares';

const PUBLISH_HINT = (
  <p className="muted small">
    Collections are published only from the machine that holds the files, with <code>dibyt publish</code>. The cloud
    stores the name and totals, never the files or the file list.
  </p>
);

export function Collections() {
  const api = useApi();
  const list = usePaged(api.collections, 15_000);
  return (
    <>
      <PageTitle title="Collections" />
      {PUBLISH_HINT}
      <Loaded load={list} empty={<p>No collections yet. Publish one with <code>dibyt publish</code> on a linked device.</p>}>
        {(collections) => (
          <table>
            <caption className="sr-only">Published collections</caption>
            <thead>
              <tr>
                <th scope="col">Name</th>
                <th scope="col">Version</th>
                <th scope="col">Files</th>
                <th scope="col">Size</th>
                <th scope="col">Source</th>
              </tr>
            </thead>
            <tbody>
              {collections.map((c) => {
                const source = sourceState(c);
                return (
                  <tr key={c.id}>
                    <td data-label="Name">
                      <Link to={`/collections/${c.id}`}>{c.name}</Link>
                    </td>
                    <td data-label="Version">{c.version ?? '—'}</td>
                    <td data-label="Files">{c.file_count}</td>
                    <td data-label="Size">{formatBytes(c.total_bytes)}</td>
                    <td data-label="Source">
                      <Badge tone={source.tone}>{source.label}</Badge> <span className="small muted">{c.source.device_name}</span>
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        )}
      </Loaded>
      <LoadMore more={list.more} loading={list.loadingMore} onClick={list.loadMore} />
    </>
  );
}

export function CollectionDetail() {
  const { id = '' } = useParams();
  const api = useApi();
  const collection = useLoad(() => api.collection(id), [api, id], 15_000);
  const shares = usePaged(api.shares, 15_000);
  const [sharing, setSharing] = useState(false);
  const [unpublishing, setUnpublishing] = useState(false);

  return (
    <Loaded load={collection} isEmpty={() => false}>
      {(c) => {
        const source = sourceState(c);
        const mine = (shares.data ?? []).filter((s) => s.collection_id === c.id);
        return (
          <>
            <PageTitle title={c.name}>
              {c.published && (
                <>
                  <button type="button" className="primary" onClick={() => setSharing(true)} disabled={sharing}>
                    Create share link
                  </button>
                  <button type="button" className="danger" onClick={() => setUnpublishing(true)}>
                    Unpublish
                  </button>
                </>
              )}
            </PageTitle>
            <p>
              <Link to="/collections">← All collections</Link>
            </p>
            <dl className="card facts">
              <dt>Status</dt>
              <dd>{c.published ? <Badge tone="ok">Published</Badge> : <Badge tone="muted">Unpublished {dateTime(c.unpublished_at)}</Badge>}</dd>
              <dt>Version</dt>
              <dd>{c.version ?? '—'}</dd>
              <dt>Files</dt>
              <dd>{c.file_count}</dd>
              <dt>Size</dt>
              <dd>{formatBytes(c.total_bytes)}</dd>
              <dt>Published</dt>
              <dd>{dateTime(c.published_at)}</dd>
              <dt>Source device</dt>
              <dd>
                {c.source.device_name} <Presence online={c.source.online} lastSeen={c.source.last_seen_at} />
              </dd>
              <dt>Download availability</dt>
              <dd>
                <Badge tone={source.tone}>{source.label}</Badge> <span className="small">{source.detail}</span>
              </dd>
            </dl>
            {PUBLISH_HINT}

            {sharing && <CreateShare collection={c} onDone={() => { setSharing(false); shares.reload(); }} />}

            <section className="card">
              <h2>Share links</h2>
              <Loaded load={shares} isEmpty={() => mine.length === 0} empty={<p className="muted">No share links for this collection.</p>}>
                {() => <ShareTable shares={mine} onChange={shares.reload} />}
              </Loaded>
              <LoadMore more={shares.more} loading={shares.loadingMore} onClick={shares.loadMore} />
            </section>

            <section className="card">
              <h2>Versions</h2>
              <table>
                <thead>
                  <tr>
                    <th scope="col">Version</th>
                    <th scope="col">Files</th>
                    <th scope="col">Size</th>
                    <th scope="col">Created</th>
                  </tr>
                </thead>
                <tbody>
                  {c.manifests.map((m) => (
                    <tr key={m.id}>
                      <td data-label="Version">{m.version}</td>
                      <td data-label="Files">{m.file_count}</td>
                      <td data-label="Size">{formatBytes(m.total_bytes)}</td>
                      <td data-label="Created">{dateTime(m.created_at)}</td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </section>

            {unpublishing && (
              <Confirm
                title={`Unpublish ${c.name}?`}
                message={
                  <p>
                    All share links for this collection stop working at once, and receivers cannot start or resume
                    downloads. The files stay on the publishing machine. To publish again, run <code>dibyt publish</code>{' '}
                    there.
                  </p>
                }
                confirmLabel="Unpublish"
                danger
                onConfirm={async () => {
                  await api.unpublish(c.id);
                  collection.reload();
                }}
                onClose={() => setUnpublishing(false)}
              />
            )}
          </>
        );
      }}
    </Loaded>
  );
}

function CreateShare({ collection, onDone }: { collection: Collection; onDone: () => void }) {
  const api = useApi();
  const [expires, setExpires] = useState('7');
  const [limit, setLimit] = useState('');
  const [scope, setScope] = useState<'download' | 'view'>('download');
  const [requireLogin, setRequireLogin] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [created, setCreated] = useState<{ share: Share; token: string } | null>(null);

  const submit = async (event: FormEvent) => {
    event.preventDefault();
    setBusy(true);
    setError(null);
    const body: NewShare = { scope, require_login: requireLogin };
    if (expires !== 'never') body.expires_at = new Date(Date.now() + Number(expires) * 86_400_000).toISOString();
    if (limit.trim()) body.max_downloads = Number(limit);
    try {
      setCreated(await api.createShare(collection.id, body));
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setBusy(false);
    }
  };

  if (created) {
    const link = `${location.origin}/share#${created.token}`;
    const status = shareStatus(created.share);
    return (
      <section className="card" aria-labelledby="new-share">
        <h2 id="new-share">Share link created</h2>
        <p>
          Copy the link now. It is shown <strong>only once</strong>; the cloud keeps only a hash of it. Anyone with the
          link can {created.share.scope === 'view' ? 'see the collection name and size' : 'download this collection'}
          {created.share.require_login ? ' after linking a device to a Dibyt account' : ''}.
        </p>
        <label>
          Link
          <input readOnly value={link} onFocus={(e) => e.currentTarget.select()} />
        </label>
        <CopyButton text={link} label="Copy link" />
        <p className="small muted">
          Status: {status.label}. Expires: {created.share.expires_at ? dateTime(created.share.expires_at) : 'never'}.
        </p>
        <button type="button" className="primary" onClick={onDone}>
          Done
        </button>
      </section>
    );
  }

  return (
    <form className="card form" onSubmit={(e) => void submit(e)} aria-labelledby="create-share">
      <h2 id="create-share">New share link for {collection.name}</h2>
      <label>
        Expires
        <select value={expires} onChange={(e) => setExpires(e.target.value)}>
          <option value="1">In 1 day</option>
          <option value="7">In 7 days</option>
          <option value="30">In 30 days</option>
          <option value="never">Never</option>
        </select>
      </label>
      <label>
        Download limit
        <input
          type="number"
          min={1}
          max={1000000}
          inputMode="numeric"
          value={limit}
          onChange={(e) => setLimit(e.target.value)}
          placeholder="No limit"
          aria-describedby="limit-help"
        />
      </label>
      <p id="limit-help" className="small muted">
        Each receiver who starts a download counts once.
      </p>
      <fieldset>
        <legend>Receivers can</legend>
        <label className="inline">
          <input type="radio" name="scope" checked={scope === 'download'} onChange={() => setScope('download')} />
          Download the files
        </label>
        <label className="inline">
          <input type="radio" name="scope" checked={scope === 'view'} onChange={() => setScope('view')} />
          Only see the name and size
        </label>
      </fieldset>
      <label className="inline">
        <input type="checkbox" checked={requireLogin} onChange={(e) => setRequireLogin(e.target.checked)} />
        Require a device linked to a Dibyt account
      </label>
      {error && (
        <p className="banner error" role="alert">
          {error}
        </p>
      )}
      <div className="dialog-actions">
        <button type="button" onClick={onDone} disabled={busy}>
          Cancel
        </button>
        <button type="submit" className="primary" disabled={busy}>
          {busy ? 'Creating…' : 'Create link'}
        </button>
      </div>
    </form>
  );
}
