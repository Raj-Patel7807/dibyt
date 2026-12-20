import { useState, type FormEvent } from 'react';
import { Link, useParams } from 'react-router';
import type { Collection, NewShare, Share } from '../api';
import { useApi } from '../auth';
import { Badge, Command, Confirm, CopyButton, ErrorBox, LoadMore, Loaded, PageTitle, Presence, useToast } from '../components';
import { dateTime, formatBytes, plural, relativeTime, shellQuote } from '../format';
import { useLoad, usePaged } from '../hooks';
import { Icon } from '../icons';
import { shareStatus, sourceState } from '../lookups';
import { ShareTable } from './Shares';

export function Collections() {
  const api = useApi();
  const list = usePaged(api.collections, 15_000);
  const [guide, setGuide] = useState(false);
  const isEmpty = list.data?.length === 0;
  return (
    <>
      <PageTitle title="Collections" lead="Folders your devices have published, with the version receivers get.">
        {list.data !== null && !isEmpty && (
          <button type="button" className="primary" aria-expanded={guide} onClick={() => setGuide(!guide)}>
            <Icon name={guide ? 'close' : 'plus'} size={18} />
            {guide ? 'Close guide' : 'Publish a folder'}
          </button>
        )}
      </PageTitle>
      {(guide || isEmpty) && <PublishGuide />}
      <Loaded load={list} empty={<p className="muted">Your first collection appears here soon after you publish it.</p>}>
        {(collections) => (
          <div className="panel">
            <table>
              <caption className="sr-only">Published collections</caption>
              <thead>
                <tr>
                  <th scope="col">Name</th>
                  <th scope="col">Availability</th>
                  <th scope="col">Device</th>
                  <th scope="col" className="num">Files</th>
                  <th scope="col" className="num">Size</th>
                  <th scope="col" className="num">Version</th>
                  <th scope="col">Updated</th>
                </tr>
              </thead>
              <tbody>
                {collections.map((c) => {
                  const source = sourceState(c);
                  return (
                    <tr key={c.id}>
                      <td data-label="Name">
                        <Link to={`/collections/${c.id}`} className="strong">
                          {c.name}
                        </Link>
                      </td>
                      <td data-label="Availability">
                        <Badge tone={source.tone}>{source.label}</Badge>
                      </td>
                      <td data-label="Device">{c.source.device_name}</td>
                      <td data-label="Files" className="num">{c.file_count.toLocaleString()}</td>
                      <td data-label="Size" className="num">{formatBytes(c.total_bytes)}</td>
                      <td data-label="Version" className="num">{c.version ?? '—'}</td>
                      <td data-label="Updated" title={dateTime(c.updated_at)}>{relativeTime(c.updated_at)}</td>
                    </tr>
                  );
                })}
              </tbody>
            </table>
          </div>
        )}
      </Loaded>
      <LoadMore more={list.more} loading={list.loadingMore} onClick={list.loadMore} />
    </>
  );
}

/** Publishing happens on the machine with the files, so the page only prepares the command. */
function PublishGuide() {
  const [path, setPath] = useState('');
  const [name, setName] = useState('');
  return (
    <section className="panel pad guide" aria-labelledby="guide">
      <div>
        <h2 id="guide">Publish a folder</h2>
        <p>
          Files are published from the machine that holds them, not through this website. Fill in the folder, then run the
          command on a linked device.
        </p>
        <p className="small muted">The cloud gets the name and totals only. File names and contents stay on the device.</p>
      </div>
      <div className="form">
        <label>
          Folder on the device
          <input value={path} onChange={(e) => setPath(e.target.value)} placeholder="/srv/datasets/maps" spellCheck={false} />
        </label>
        <label>
          Collection name
          <input value={name} maxLength={128} onChange={(e) => setName(e.target.value)} placeholder="maps" />
        </label>
        <Command text={`dibyt publish --path ${shellQuote(path || '/srv/datasets/maps')} --name ${shellQuote(name || 'maps')}`} />
      </div>
    </section>
  );
}

export function CollectionDetail() {
  const { id = '' } = useParams();
  const api = useApi();
  const toast = useToast();
  const collection = useLoad(() => api.collection(id), [api, id], 15_000);
  const shares = useLoad(() => api.allShares(), [api], 15_000);
  const [sharing, setSharing] = useState(false);
  const [unpublishing, setUnpublishing] = useState(false);

  return (
    <Loaded load={collection} isEmpty={() => false}>
      {(c) => {
        const source = sourceState(c);
        const mine = (shares.data ?? []).filter((s) => s.collection_id === c.id);
        return (
          <>
            <PageTitle
              title={c.name}
              back={['/collections', 'Collections']}
              lead={`${plural(c.file_count, 'file')}, ${formatBytes(c.total_bytes)}${c.version ? `, version ${c.version}` : ''}`}
            >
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

            {sharing && (
              <CreateShare
                collection={c}
                onCreated={shares.reload}
                onDone={() => setSharing(false)}
              />
            )}

            <div className="columns">
              <div>
                <section className="panel" aria-labelledby="links">
                  <div className="panel-head">
                    <h2 id="links">Share links</h2>
                  </div>
                  <Loaded
                    load={shares}
                    isEmpty={() => mine.length === 0}
                    empty={
                      <p className="muted pad">
                        {c.published
                          ? 'No links yet. Create one to let someone download this collection.'
                          : 'No links for this collection.'}
                      </p>
                    }
                  >
                    {() => <ShareTable shares={mine} onChange={shares.reload} />}
                  </Loaded>
                </section>
                <section className="panel" aria-labelledby="versions">
                  <div className="panel-head">
                    <h2 id="versions">Versions</h2>
                  </div>
                  <table>
                    <thead>
                      <tr>
                        <th scope="col">Version</th>
                        <th scope="col" className="num">Files</th>
                        <th scope="col" className="num">Size</th>
                        <th scope="col">Created</th>
                      </tr>
                    </thead>
                    <tbody>
                      {c.manifests.map((m) => (
                        <tr key={m.id}>
                          <td data-label="Version">
                            {m.version} {m.version === c.version && <Badge tone="info">Current</Badge>}
                          </td>
                          <td data-label="Files" className="num">{m.file_count.toLocaleString()}</td>
                          <td data-label="Size" className="num">{formatBytes(m.total_bytes)}</td>
                          <td data-label="Created">{dateTime(m.created_at)}</td>
                        </tr>
                      ))}
                    </tbody>
                  </table>
                </section>
              </div>

              <section className="panel" aria-labelledby="about">
                <div className="panel-head">
                  <h2 id="about">Details</h2>
                </div>
                <dl className="facts pad">
                  <dt>Status</dt>
                  <dd>{c.published ? <Badge tone="ok">Published</Badge> : `Unpublished ${dateTime(c.unpublished_at)}`}</dd>
                  <dt>Download availability</dt>
                  <dd>
                    <Badge tone={source.tone}>{source.label}</Badge>
                    <p className="small muted">{source.detail}</p>
                  </dd>
                  <dt>Source device</dt>
                  <dd>
                    {c.source.device_name} <Presence online={c.source.online} lastSeen={c.source.last_seen_at} />
                  </dd>
                  <dt>First published</dt>
                  <dd>{dateTime(c.published_at)}</dd>
                  <dt>Collection ID</dt>
                  <dd className="with-copy">
                    <code>{c.id}</code>
                    <CopyButton text={c.id} label="Copy ID" iconOnly />
                  </dd>
                  <dt>New version</dt>
                  <dd>
                    <p className="small muted">Run this on {c.source.device_name} after the files changed.</p>
                    <Command text={`dibyt publish --collection ${c.id} --name ${shellQuote(c.name)} --path <folder>`} />
                  </dd>
                </dl>
              </section>
            </div>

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
                  shares.reload();
                  toast(`${c.name} is no longer published`);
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

interface CreateShareProps {
  collection: Collection;
  onCreated: () => void;
  onDone: () => void;
}

function CreateShare({ collection, onCreated, onDone }: CreateShareProps) {
  const api = useApi();
  const [expires, setExpires] = useState('7');
  const [limit, setLimit] = useState('');
  const [scope, setScope] = useState<'download' | 'view'>('download');
  const [requireLogin, setRequireLogin] = useState(false);
  const [error, setError] = useState<Error | null>(null);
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
      onCreated();
    } catch (err) {
      setError(err instanceof Error ? err : new Error(String(err)));
    } finally {
      setBusy(false);
    }
  };

  if (created) {
    const link = `${location.origin}/share#${created.token}`;
    const status = shareStatus(created.share);
    const source = sourceState(collection);
    return (
      <section className="panel pad focus" aria-labelledby="new-share">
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
        {source.tone !== 'ok' && (
          <div className="notice warn">
            <Icon name="alert" />
            <span>Downloads cannot start yet. {source.detail}</span>
          </div>
        )}
        <div className="actions">
          <CopyButton text={link} label="Copy link" />
          <button type="button" className="primary" onClick={onDone}>
            Done
          </button>
          <span className="small muted">
            {status.label}. Expires: {created.share.expires_at ? dateTime(created.share.expires_at) : 'never'}.
          </span>
        </div>
      </section>
    );
  }

  return (
    <form className="panel pad focus form share-form" onSubmit={(e) => void submit(e)} aria-labelledby="create-share">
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
      <div>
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
      </div>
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
      {error && <ErrorBox error={error} />}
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
