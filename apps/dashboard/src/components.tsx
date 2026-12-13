import { useEffect, useId, useRef, useState, type ReactNode } from 'react';
import { NavLink, Outlet } from 'react-router';
import { useAuth } from './auth';
import { useOnline, type Load } from './hooks';
import { relativeTime } from './format';

const NAV = [
  ['/', 'Overview'],
  ['/devices', 'Devices'],
  ['/collections', 'Collections'],
  ['/shares', 'Shares'],
  ['/transfers', 'Transfers'],
  ['/activity', 'Activity'],
  ['/settings', 'Settings'],
] as const;

/** The Dibyt mark: a file split into chunks, drawn as three bars. */
export function LogoMark({ size = 28 }: { size?: number }) {
  return (
    <svg width={size} height={size} viewBox="0 0 32 32" aria-hidden="true" focusable="false" className="mark">
      <rect width="32" height="32" rx="8" />
      <rect x="8" y="8" width="10" height="4" rx="2" fill="#fff" />
      <rect x="8" y="14" width="16" height="4" rx="2" fill="#fff" />
      <rect x="8" y="20" width="12" height="4" rx="2" fill="#fff" fillOpacity="0.7" />
    </svg>
  );
}

export function Logo() {
  return (
    <span className="brand">
      <LogoMark />
      Dibyt
    </span>
  );
}

export function Layout() {
  const { account, signOut } = useAuth();
  const online = useOnline();
  return (
    <div className="shell">
      <a className="skip" href="#main">
        Skip to content
      </a>
      <header className="top">
        <Logo />
        <nav aria-label="Main">
          <ul>
            {NAV.map(([to, label]) => (
              <li key={to}>
                <NavLink to={to} end={to === '/'}>
                  {label}
                </NavLink>
              </li>
            ))}
          </ul>
        </nav>
        <div className="who">
          <span title={account?.email}>{account?.email}</span>
          <button type="button" className="link" onClick={() => void signOut()}>
            Sign out
          </button>
        </div>
      </header>
      {!online && (
        <p className="banner warn" role="status">
          You are offline. The data below may be out of date.
        </p>
      )}
      <main id="main" tabIndex={-1}>
        <Outlet />
      </main>
    </div>
  );
}

export function PageTitle({ title, children }: { title: string; children?: ReactNode }) {
  useEffect(() => {
    document.title = `${title} · Dibyt`;
  }, [title]);
  return (
    <div className="page-title">
      <h1>{title}</h1>
      {children && <div className="actions">{children}</div>}
    </div>
  );
}

/** Shows loading, error and empty states around data from the API. */
export function Loaded<T>({
  load,
  empty,
  isEmpty = (data) => Array.isArray(data) && data.length === 0,
  children,
}: {
  load: Load<T>;
  empty?: ReactNode;
  isEmpty?: (data: T) => boolean;
  children: (data: T) => ReactNode;
}) {
  if (load.data === null) {
    if (load.error) return <ErrorBox error={load.error} retry={load.reload} />;
    return (
      <p className="muted" role="status">
        Loading…
      </p>
    );
  }
  return (
    <>
      {load.error && <ErrorBox error={load.error} retry={load.reload} stale />}
      {isEmpty(load.data) && empty ? <div className="empty">{empty}</div> : children(load.data)}
    </>
  );
}

export function ErrorBox({ error, retry, stale = false }: { error: Error; retry?: () => void; stale?: boolean }) {
  return (
    <div className="banner error" role="alert">
      <span>
        {stale ? 'Could not refresh: ' : ''}
        {error.message}
      </span>
      {retry && (
        <button type="button" onClick={retry}>
          Try again
        </button>
      )}
    </div>
  );
}

export type Tone = 'ok' | 'warn' | 'bad' | 'info' | 'muted';

export function Badge({ tone, children }: { tone: Tone; children: ReactNode }) {
  return <span className={`badge ${tone}`}>{children}</span>;
}

/** Online state comes from the cloud: a device is online if its last heartbeat is recent. */
export function Presence({ online, lastSeen, revoked = false }: { online: boolean; lastSeen: string | null; revoked?: boolean }) {
  if (revoked) return <Badge tone="muted">Revoked</Badge>;
  return (
    <span className="presence">
      <Badge tone={online ? 'ok' : 'muted'}>{online ? 'Online' : 'Offline'}</Badge>
      <span className="muted small">seen {relativeTime(lastSeen)}</span>
    </span>
  );
}

export function Progress({ value, label }: { value: number; label: string }) {
  return (
    <div className="progress" role="progressbar" aria-label={label} aria-valuemin={0} aria-valuemax={100} aria-valuenow={value}>
      <div style={{ width: `${value}%` }} />
    </div>
  );
}

/**
 * A modal confirmation built on <dialog>: the browser handles focus trapping and the
 * Escape key.
 */
export function Confirm({
  title,
  message,
  confirmLabel,
  danger = false,
  onConfirm,
  onClose,
}: {
  title: string;
  message: ReactNode;
  confirmLabel: string;
  danger?: boolean;
  onConfirm: () => Promise<void> | void;
  onClose: () => void;
}) {
  const ref = useRef<HTMLDialogElement>(null);
  const titleId = useId();
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  useEffect(() => {
    const dialog = ref.current;
    if (!dialog || dialog.open) return;
    if (typeof dialog.showModal === 'function') dialog.showModal();
    else dialog.setAttribute('open', ''); // older browsers and test DOMs
  }, []);
  const confirm = async () => {
    setBusy(true);
    setError(null);
    try {
      await onConfirm();
      onClose();
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
      setBusy(false);
    }
  };
  return (
    <dialog ref={ref} aria-labelledby={titleId} onCancel={onClose}>
      <h2 id={titleId}>{title}</h2>
      <div>{message}</div>
      {error && (
        <p className="banner error" role="alert">
          {error}
        </p>
      )}
      <div className="dialog-actions">
        <button type="button" onClick={onClose} disabled={busy}>
          Cancel
        </button>
        <button type="button" className={danger ? 'danger' : 'primary'} onClick={() => void confirm()} disabled={busy}>
          {busy ? 'Working…' : confirmLabel}
        </button>
      </div>
    </dialog>
  );
}

export function CopyButton({ text, label = 'Copy' }: { text: string; label?: string }) {
  const [state, setState] = useState<'idle' | 'copied' | 'failed'>('idle');
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(text);
      setState('copied');
    } catch {
      setState('failed');
    }
  };
  return (
    <>
      <button type="button" onClick={() => void copy()}>
        {label}
      </button>
      <span className="small muted" role="status">
        {state === 'copied' ? 'Copied' : state === 'failed' ? 'Copy failed: select the text and copy it' : ''}
      </span>
    </>
  );
}

export function LoadMore({ more, loading, onClick }: { more: boolean; loading: boolean; onClick: () => void }) {
  if (!more) return null;
  return (
    <button type="button" className="load-more" onClick={onClick} disabled={loading}>
      {loading ? 'Loading…' : 'Load more'}
    </button>
  );
}
