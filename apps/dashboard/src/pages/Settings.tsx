import { useState, type FormEvent } from 'react';
import { useAuth } from '../auth';
import { Command, ErrorBox, PageTitle } from '../components';
import { dateTime } from '../format';

interface LocalStatus {
  product: string;
  version: string;
  collections: number;
  transfers: { total: number; active: number };
}

// The local agent API (dibyt-server, api_port 9081) answers only on this computer's
// loopback address, and only to origins listed in its api_origins setting.
const LOCAL_API = 'http://127.0.0.1:9081';

export function Settings() {
  const { account } = useAuth();
  return (
    <>
      <PageTitle title="Settings" />
      <section className="panel pad" aria-labelledby="account">
        <h2 id="account">Account</h2>
        <dl className="facts">
          <dt>Email</dt>
          <dd>{account?.email}</dd>
          <dt>Created</dt>
          <dd>{dateTime(account?.created_at ?? null)}</dd>
        </dl>
      </section>
      <section className="panel pad" aria-labelledby="link-help">
        <h2 id="link-help">Agent settings</h2>
        <p>
          Settings live on each machine, not in the cloud; <code>dibyt config show</code> lists them. Before you share,
          tell the agent which address receivers can reach, then restart <code>dibyt-server</code>.
        </p>
        <Command text="dibyt config set advertise_endpoint <host>:9080" />
      </section>
      <LocalAgent />
    </>
  );
}

function LocalAgent() {
  const [token, setToken] = useState('');
  const [status, setStatus] = useState<LocalStatus | null>(null);
  const [error, setError] = useState<Error | null>(null);
  const [busy, setBusy] = useState(false);

  const check = async (event: FormEvent) => {
    event.preventDefault();
    setBusy(true);
    setError(null);
    try {
      const res = await fetch(`${LOCAL_API}/api/v1/status`, { headers: { Authorization: `Bearer ${token}` } });
      if (!res.ok) throw new Error(res.status === 401 ? 'the token was not accepted' : `HTTP ${res.status}`);
      setStatus((await res.json()) as LocalStatus);
    } catch (err) {
      setStatus(null);
      setError(
        new Error(
          `${err instanceof Error ? err.message : String(err)}. Is dibyt-server running on this computer, and is ${location.origin} in its api_origins setting?`,
        ),
      );
    } finally {
      setBusy(false);
    }
  };

  return (
    <section className="panel pad" aria-labelledby="local">
      <h2 id="local">This computer's agent</h2>
      <p className="small muted">
        Reads the local agent API at {LOCAL_API}. The token is in the agent home's <code>token</code> file. It is sent
        only to this computer and is not saved.
      </p>
      <form className="form" onSubmit={(e) => void check(e)}>
        <label>
          Local API token
          <input type="password" autoComplete="off" value={token} onChange={(e) => setToken(e.target.value)} />
        </label>
        <button type="submit" disabled={busy || !token}>
          {busy ? 'Checking…' : 'Check local agent'}
        </button>
      </form>
      {error && <ErrorBox error={error} />}
      {status && (
        <dl className="facts" aria-live="polite">
          <dt>Agent</dt>
          <dd>
            {status.product} {status.version}
          </dd>
          <dt>Collections</dt>
          <dd>{status.collections}</dd>
          <dt>Transfers</dt>
          <dd>
            {status.transfers.total} ({status.transfers.active} active)
          </dd>
        </dl>
      )}
    </section>
  );
}
