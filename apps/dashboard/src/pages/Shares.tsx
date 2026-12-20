import { useState } from 'react';
import { Link } from 'react-router';
import type { Share } from '../api';
import { useApi } from '../auth';
import { Badge, Confirm, Empty, LoadMore, Loaded, PageTitle, useToast } from '../components';
import { dateTime, relativeTime } from '../format';
import { usePaged } from '../hooks';
import { shareStatus, useNames } from '../lookups';

export function Shares() {
  const api = useApi();
  const list = usePaged(api.shares, 15_000);
  return (
    <>
      <PageTitle
        title="Share links"
        lead="A link is shown only once, when you create it. To share again, create a new one from the collection."
      />
      <Loaded
        load={list}
        empty={
          <Empty title="No share links yet">
            <p>
              Open a <Link to="/collections">collection</Link> and create a link for the person who should get the files.
            </p>
          </Empty>
        }
      >
        {(shares) => (
          <div className="panel">
            <ShareTable shares={shares} onChange={list.reload} showCollection />
          </div>
        )}
      </Loaded>
      <LoadMore more={list.more} loading={list.loadingMore} onClick={list.loadMore} />
    </>
  );
}

export function ShareTable({ shares, onChange, showCollection = false }: { shares: Share[]; onChange: () => void; showCollection?: boolean }) {
  const api = useApi();
  const names = useNames();
  const toast = useToast();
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
                    <Link to={`/collections/${s.collection_id}`} className="strong">
                      {names.collectionName(s.collection_id)}
                    </Link>
                  </td>
                )}
                <td data-label="Status">
                  <Badge tone={status.tone}>{status.label}</Badge>
                </td>
                <td data-label="Access">
                  {s.scope === 'view' ? 'View only' : 'Download'}
                  {s.require_login ? ', account needed' : ''}
                </td>
                <td data-label="Downloads">
                  {s.download_count}
                  {s.max_downloads !== null ? ` of ${s.max_downloads}` : ''}
                </td>
                <td data-label="Expires" title={dateTime(s.expires_at)}>{s.expires_at ? relativeTime(s.expires_at) : 'Never'}</td>
                <td data-label="Created" title={dateTime(s.created_at)}>{relativeTime(s.created_at)}</td>
                <td className="row-actions">
                  {!s.revoked_at && (
                    <button type="button" className="danger quiet" onClick={() => setRevoking(s)}>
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
            toast('Share link revoked');
          }}
          onClose={() => setRevoking(null)}
        />
      )}
    </>
  );
}
