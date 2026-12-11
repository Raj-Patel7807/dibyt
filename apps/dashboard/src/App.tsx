import React, { useState } from 'react';

interface EngineStatusResponse {
  product: string;
  version: string;
  uptime_seconds: number;
  collections: number;
  transfers: { total: number; active: number };
}

// Local API served by `dibyt-server` on 127.0.0.1 (agent setting api_port, default 9081).
// Override at build time with VITE_DIBYT_API_URL. The page's origin must be listed in
// the agent's api_origins setting (default http://127.0.0.1:3000 and http://localhost:3000).
const API_URL: string = import.meta.env.VITE_DIBYT_API_URL ?? 'http://127.0.0.1:9081';
const STATUS_URL = `${API_URL}/api/v1/status`;

export const App: React.FC = () => {
  const [status, setStatus] = useState<EngineStatusResponse | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [token, setToken] = useState<string>('');
  const [loading, setLoading] = useState<boolean>(false);

  const fetchStatus = async () => {
    setLoading(true);
    setError(null);
    try {
      const res = await fetch(STATUS_URL, {
        headers: {
          Authorization: `Bearer ${token}`,
        },
      });

      if (!res.ok) {
        throw new Error(`HTTP Error: ${res.status} ${res.statusText}`);
      }

      const data: EngineStatusResponse = await res.json();
      setStatus(data);
    } catch (err: unknown) {
      const reason = err instanceof Error ? err.message : 'request failed';
      setError(`${reason}. Is dibyt-server running with its local API on ${API_URL}?`);
    } finally {
      setLoading(false);
    }
  };

  return (
    <div style={{ padding: '2rem', maxWidth: '800px', margin: '0 auto' }}>
      <header style={{ borderBottom: '1px solid #334155', paddingBottom: '1rem', marginBottom: '2rem' }}>
        <h1 style={{ margin: 0, fontSize: '1.75rem', color: '#38bdf8' }}>Dibyt Management Console</h1>
        <p style={{ margin: '0.25rem 0 0', color: '#94a3b8' }}>
          Preview: status of the local agent API (token from the agent home's token file).
        </p>
      </header>

      <section style={{ background: '#1e293b', padding: '1.5rem', borderRadius: '8px', marginBottom: '1.5rem' }}>
        <h2 style={{ fontSize: '1.1rem', marginTop: 0 }}>API Authentication</h2>
        <div style={{ display: 'flex', gap: '0.5rem' }}>
          <input
            type="password"
            placeholder="Enter Bearer Token"
            value={token}
            onChange={(e) => setToken(e.target.value)}
            style={{
              flex: 1,
              padding: '0.5rem 0.75rem',
              borderRadius: '4px',
              border: '1px solid #475569',
              background: '#0f172a',
              color: '#f8fafc',
            }}
          />
          <button
            onClick={fetchStatus}
            disabled={loading || !token}
            style={{
              padding: '0.5rem 1rem',
              borderRadius: '4px',
              border: 'none',
              background: '#0284c7',
              color: '#fff',
              cursor: 'pointer',
              fontWeight: 500,
            }}
          >
            {loading ? 'Refreshing...' : 'Query Engine'}
          </button>
        </div>
      </section>

      {error && (
        <div style={{ background: '#7f1d1d', color: '#fecaca', padding: '1rem', borderRadius: '6px', marginBottom: '1.5rem' }}>
          <strong>Error:</strong> {error}
        </div>
      )}

      {status && (
        <section style={{ display: 'grid', gridTemplateColumns: 'repeat(auto-fit, minmax(200px, 1fr))', gap: '1rem' }}>
          <div style={{ background: '#1e293b', padding: '1rem', borderRadius: '8px' }}>
            <span style={{ color: '#94a3b8', fontSize: '0.85rem' }}>Published Collections</span>
            <div style={{ fontSize: '1.5rem', fontWeight: 600, marginTop: '0.25rem' }}>{status.collections}</div>
          </div>
          <div style={{ background: '#1e293b', padding: '1rem', borderRadius: '8px' }}>
            <span style={{ color: '#94a3b8', fontSize: '0.85rem' }}>Transfers</span>
            <div style={{ fontSize: '1.5rem', fontWeight: 600, marginTop: '0.25rem', color: '#4ade80' }}>{status.transfers.total}</div>
          </div>
          <div style={{ background: '#1e293b', padding: '1rem', borderRadius: '8px' }}>
            <span style={{ color: '#94a3b8', fontSize: '0.85rem' }}>Active Transfers</span>
            <div style={{ fontSize: '1.5rem', fontWeight: 600, marginTop: '0.25rem', color: '#facc15' }}>{status.transfers.active}</div>
          </div>
        </section>
      )}
    </div>
  );
};
