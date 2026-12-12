import { useState, type FormEvent } from 'react';
import type { Device } from '../api';
import { useApi } from '../auth';
import { Confirm, CopyButton, LoadMore, Loaded, PageTitle, Presence } from '../components';
import { dateTime } from '../format';
import { usePaged } from '../hooks';

export function Devices() {
  const api = useApi();
  const list = usePaged(api.devices, 15_000);
  const [adding, setAdding] = useState(false);
  const [revoking, setRevoking] = useState<Device | null>(null);

  return (
    <>
      <PageTitle title="Devices">
        <button type="button" className="primary" onClick={() => setAdding(true)} disabled={adding}>
          Add device
        </button>
      </PageTitle>
      {adding && <AddDevice onDone={() => { setAdding(false); list.reload(); }} />}
      <Loaded load={list} empty={<p>No devices yet. Add one to link an agent to this account.</p>}>
        {(devices) => (
          <table>
            <caption className="sr-only">Devices linked to this account</caption>
            <thead>
              <tr>
                <th scope="col">Name</th>
                <th scope="col">Status</th>
                <th scope="col">Platform</th>
                <th scope="col">Agent</th>
                <th scope="col">Data address</th>
                <th scope="col">Added</th>
                <th scope="col"><span className="sr-only">Actions</span></th>
              </tr>
            </thead>
            <tbody>
              {devices.map((d) => (
                <tr key={d.id}>
                  <td data-label="Name">{d.name}</td>
                  <td data-label="Status">
                    <Presence online={d.online} lastSeen={d.last_seen_at} revoked={d.revoked_at !== null} />
                  </td>
                  <td data-label="Platform">{d.platform}</td>
                  <td data-label="Agent">{d.agent_version}</td>
                  <td data-label="Data address">
                    {d.data_endpoint ?? 'Not set'}
                    {d.data_fingerprint && (
                      <div className="muted small">
                        <code title={`sha256:${d.data_fingerprint}`}>TLS {d.data_fingerprint.slice(0, 12)}…</code>{' '}
                        <CopyButton text={`sha256:${d.data_fingerprint}`} label="Copy fingerprint" />
                      </div>
                    )}
                  </td>
                  <td data-label="Added">{dateTime(d.created_at)}</td>
                  <td>
                    {!d.revoked_at && (
                      <button type="button" className="danger" onClick={() => setRevoking(d)}>
                        Revoke
                      </button>
                    )}
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        )}
      </Loaded>
      <LoadMore more={list.more} loading={list.loadingMore} onClick={list.loadMore} />
      {revoking && (
        <Confirm
          title={`Revoke ${revoking.name}?`}
          message={
            <p>
              The agent on this device can no longer reach the cloud. Its open commands expire and its collections stop
              being available through share links. This cannot be undone; add the device again to reconnect it.
            </p>
          }
          confirmLabel="Revoke device"
          danger
          onConfirm={async () => {
            await api.revokeDevice(revoking.id);
            list.reload();
          }}
          onClose={() => setRevoking(null)}
        />
      )}
    </>
  );
}

function AddDevice({ onDone }: { onDone: () => void }) {
  const api = useApi();
  const [name, setName] = useState('');
  const [platform, setPlatform] = useState('linux');
  const [error, setError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);
  const [created, setCreated] = useState<{ device: Device; credential: string } | null>(null);

  const submit = async (event: FormEvent) => {
    event.preventDefault();
    setBusy(true);
    setError(null);
    try {
      setCreated(await api.createDevice(name.trim(), platform));
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setBusy(false);
    }
  };

  if (created) {
    const command = `dibyt cloud link --url ${location.origin} --device ${created.device.id} --credential-file cred.txt`;
    return (
      <section className="card" aria-labelledby="new-device">
        <h2 id="new-device">Link {created.device.name}</h2>
        <p>
          This is the device credential. It is shown <strong>only once</strong>. Save it in a file named{' '}
          <code>cred.txt</code> on that machine, then run the command below and restart <code>dibyt-server</code>.
        </p>
        <label>
          Credential
          <input readOnly value={created.credential} onFocus={(e) => e.currentTarget.select()} />
        </label>
        <CopyButton text={created.credential} label="Copy credential" />
        <pre className="command">{command}</pre>
        <CopyButton text={command} label="Copy command" />
        <p>
          <button type="button" className="primary" onClick={onDone}>
            Done
          </button>
        </p>
      </section>
    );
  }

  return (
    <form className="card form" onSubmit={(e) => void submit(e)} aria-labelledby="add-device">
      <h2 id="add-device">Add a device</h2>
      <label>
        Name
        <input required maxLength={100} value={name} onChange={(e) => setName(e.target.value)} placeholder="build-server" />
      </label>
      <label>
        Platform
        <select value={platform} onChange={(e) => setPlatform(e.target.value)}>
          <option value="linux">Linux</option>
          <option value="windows">Windows</option>
          <option value="macos">macOS</option>
          <option value="other">Other</option>
        </select>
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
        <button type="submit" className="primary" disabled={busy || !name.trim()}>
          {busy ? 'Adding…' : 'Add device'}
        </button>
      </div>
    </form>
  );
}
