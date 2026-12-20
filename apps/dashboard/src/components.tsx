import { createContext, useCallback, useContext, useEffect, useId, useRef, useState, type ReactNode } from 'react';
import { Link, NavLink, Outlet, useLocation, useNavigate } from 'react-router';
import { useAuth } from './auth';
import { useOnline, type Load } from './hooks';
import { relativeTime } from './format';
import { Icon, type IconName } from './icons';

const NAV: readonly [string, string, IconName][] = [
  ['/', 'Overview', 'overview'],
  ['/collections', 'Collections', 'collections'],
  ['/shares', 'Share links', 'shares'],
  ['/transfers', 'Transfers', 'transfers'],
  ['/devices', 'Devices', 'devices'],
  ['/activity', 'Activity', 'activity'],
  ['/settings', 'Settings', 'settings'],
];

/** The Dibyt mark: a letter D made of data blocks, with one block still on its way. */
export function LogoMark({ size = 28 }: { size?: number }) {
  return (
    <svg width={size} height={size} viewBox="0 0 32 32" aria-hidden="true" focusable="false" className="mark">
      <path d="M4 4h7v7H4zM4 12.5h7v7H4zM4 21h7v7H4zM12.5 4h7v7h-7zM12.5 21h7v7h-7z" />
      <path d="M21 12.5h7v7h-7z" className="moving" />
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

const ToastContext = createContext<(message: string) => void>(() => undefined);

/** Shows a short confirmation after an action succeeded. */
export const useToast = () => useContext(ToastContext);

export function Layout() {
  const { account, signOut } = useAuth();
  const online = useOnline();
  const navigate = useNavigate();
  const { pathname } = useLocation();
  const [menu, setMenu] = useState(false);
  const [toast, setToast] = useState<{ id: number; message: string } | null>(null);
  const showToast = useCallback((message: string) => setToast({ id: Date.now(), message }), []);

  useEffect(() => setMenu(false), [pathname]);
  useEffect(() => {
    if (!toast) return;
    const timer = setTimeout(() => setToast(null), 5000);
    return () => clearTimeout(timer);
  }, [toast]);

  const leave = async () => {
    await signOut();
    navigate('/login');
  };

  return (
    <div className="shell">
      <a className="skip" href="#main">
        Skip to content
      </a>
      <header className={menu ? 'side open' : 'side'}>
        <div className="side-head">
          <Link to="/" className="home" aria-label="Dibyt home">
            <Logo />
          </Link>
          <button type="button" className="menu" aria-expanded={menu} aria-controls="menu" onClick={() => setMenu(!menu)}>
            <Icon name={menu ? 'close' : 'menu'} />
            <span className="sr-only">Menu</span>
          </button>
        </div>
        <div className="side-body" id="menu">
          <nav aria-label="Main">
            <ul>
              {NAV.map(([to, label, icon]) => (
                <li key={to}>
                  <NavLink to={to} end={to === '/'}>
                    <Icon name={icon} />
                    {label}
                  </NavLink>
                </li>
              ))}
            </ul>
          </nav>
          <div className="who">
            <span title={account?.email}>{account?.email}</span>
            <button type="button" onClick={() => void leave()}>
              <Icon name="signout" size={18} />
              Sign out
            </button>
          </div>
        </div>
      </header>
      <div className="content">
        {!online && (
          <p className="notice warn offline" role="status">
            You are offline. The data below may be out of date.
          </p>
        )}
        <main id="main" tabIndex={-1}>
          <ToastContext.Provider value={showToast}>
            <Outlet />
          </ToastContext.Provider>
        </main>
      </div>
      <div className="toasts" role="status">
        {toast && (
          <p key={toast.id} className="toast">
            <Icon name="check" size={18} />
            {toast.message}
          </p>
        )}
      </div>
    </div>
  );
}

export function PageTitle({ title, back, lead, children }: { title: string; back?: [string, string]; lead?: ReactNode; children?: ReactNode }) {
  useEffect(() => {
    document.title = `${title} - Dibyt`;
  }, [title]);
  return (
    <div className="page-title">
      <div>
        {back && (
          <Link to={back[0]} className="back">
            {back[1]}
          </Link>
        )}
        <h1>{title}</h1>
        {lead && <p className="lead">{lead}</p>}
      </div>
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
    return <Loading />;
  }
  return (
    <>
      {load.error && <ErrorBox error={load.error} retry={load.reload} stale />}
      {isEmpty(load.data) && empty ? empty : children(load.data)}
    </>
  );
}

export function Loading() {
  return (
    <div className="loading" role="status">
      <span className="blocks strip" aria-hidden="true">
        {Array.from({ length: 6 }, (_, i) => (
          <i key={i} />
        ))}
      </span>
      Loading…
    </div>
  );
}

export function Empty({ title, children }: { title: string; children?: ReactNode }) {
  return (
    <div className="empty">
      <span className="blocks strip" aria-hidden="true">
        {Array.from({ length: 8 }, (_, i) => (
          <i key={i} />
        ))}
      </span>
      <h2>{title}</h2>
      {children}
    </div>
  );
}

export function ErrorBox({ error, retry, stale = false }: { error: Error; retry?: () => void; stale?: boolean }) {
  return (
    <div className="notice bad" role="alert">
      <Icon name="alert" />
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
      {!online && <span className="muted small">{lastSeen ? `seen ${relativeTime(lastSeen)}` : 'never connected'}</span>}
    </span>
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
        <p className="notice bad" role="alert">
          {error}
        </p>
      )}
      <div className="dialog-actions">
        <button type="button" onClick={onClose} disabled={busy}>
          Go back
        </button>
        <button type="button" className={danger ? 'primary danger' : 'primary'} onClick={() => void confirm()} disabled={busy}>
          {busy ? 'Working…' : confirmLabel}
        </button>
      </div>
    </dialog>
  );
}

export function CopyButton({ text, label = 'Copy', iconOnly = false }: { text: string; label?: string; iconOnly?: boolean }) {
  const [state, setState] = useState<'idle' | 'copied' | 'failed'>('idle');
  useEffect(() => {
    if (state !== 'copied') return;
    const timer = setTimeout(() => setState('idle'), 2000);
    return () => clearTimeout(timer);
  }, [state]);
  const copy = async () => {
    try {
      await navigator.clipboard.writeText(text);
      setState('copied');
    } catch {
      setState('failed');
    }
  };
  return (
    <span className="copy">
      <button type="button" className={iconOnly ? 'icon-only' : undefined} title={iconOnly ? label : undefined} onClick={() => void copy()}>
        <Icon name={state === 'copied' ? 'check' : 'copy'} size={18} />
        <span className={iconOnly ? 'sr-only' : undefined}>{label}</span>
      </button>
      <span className="small muted" role="status">
        {state === 'copied' ? 'Copied' : state === 'failed' ? 'Copy failed: select the text and copy it' : ''}
      </span>
    </span>
  );
}

/** A terminal command to run, with a copy button. */
export function Command({ text, label = 'Copy command' }: { text: string; label?: string }) {
  return (
    <div className="command">
      <pre tabIndex={0}>
        <code>{text}</code>
      </pre>
      <CopyButton text={text} label={label} iconOnly />
    </div>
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
