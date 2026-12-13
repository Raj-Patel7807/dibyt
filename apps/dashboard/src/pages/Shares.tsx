import { useState } from 'react';
import { Link } from 'react-router';
import type { Share } from '../api';
import { useApi } from '../auth';
import { Badge, Confirm, LoadMore, Loaded, PageTitle } from '../components';
import { dateTime } from '../format';
import { usePaged } from '../hooks';
import { shareStatus, useNames } from '../lookups';

export function Shares() {
  const api = useApi();
  const list = usePaged(api.shares, 15_000);
  return (
    <>
      <PageTitle title="Share links" />
      <p className="muted small">
        A link is shown only once, when it is created. To share again, create a new link from the collection page.
      </p>
      <Loaded load={list} empty={<p>No share links yet. Open a <Link to="/collections">collection</Link> to create one.</p>}>
        {(shares) => <ShareTable shares={shares} onChange={list.reload} showCollection />}
      </Loaded>
      <LoadMore more={list.more} loading={list.loadingMore} onClick={list.loadMore} />
    </>
  );
}

export function ShareTable({ shares, onChange, showCollection = false }: { shares: Share[]; onChange: () => void; showCollection?: boolean }) {
  const api = useApi();
  const names = useNames();
  const [revoking, setRevoking] = useState<Share | null>(null);
  return (
    <>
      <table>
        <caption className="sr-only">Share links</caption>
        <thead>
          <tr>
            {showCollection && <th scope="col">Collection</th>}
            <th scope="col">Status</th>
            <th scope="col">Access</th>
            <th scope="col">Downloads</th>
            <th scope="col">Expires</th>
            <th scope="col">Created</th>
            <th scope="col"><span className="sr-only">Actions</span></th>
          </tr>
        </thead>
        <tbody>
          {shares.map((s) => {
            const status = shareStatus(s);
            return (
              <tr key={s.id}>
                {showCollection && (
                  <td data-label="Collection">
                    <Link to={`/collections/${s.collection_id}`}>{names.collectionName(s.collection_id)}</Link>
                  </td>
                )}
                <td data-label="Status">
                  <Badge tone={status.tone}>{status.label}</Badge>
                </td>
                <td data-label="Access">
                  {s.scope === 'view' ? 'View only' : 'Download'}
                  {s.require_login ? ' · login required' : ''}
                </td>
                <td data-label="Downloads">
                  {s.download_count}
                  {s.max_downloads !== null ? ` of ${s.max_downloads}` : ''}
                </td>
                <td data-label="Expires">{s.expires_at ? dateTime(s.expires_at) : 'Never'}</td>
                <td data-label="Created">{dateTime(s.created_at)}</td>
                <td>
                  {!s.revoked_at && (
                    <button type="button" className="danger" onClick={() => setRevoking(s)}>
                      Revoke
                    </button>
                  )}
                </td>
              </tr>
            );
          })}
        </tbody>
      </table>
      {revoking && (
        <Confirm
          title="Revoke this share link?"
          message={
            <p>
              The link stops working at once. Receivers cannot start or resume downloads with it. A download that is
              already running may finish its current connection.
            </p>
          }
          confirmLabel="Revoke link"
          danger
          onConfirm={async () => {
            await api.revokeShare(revoking.id);
            onChange();
          }}
          onClose={() => setRevoking(null)}
        />
      )}
    </>
  );
}
