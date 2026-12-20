import { useState, type FormEvent } from 'react';
import { Link, Navigate, useLocation, useSearchParams } from 'react-router';
import { useAuth } from '../auth';
import { ErrorBox, Logo, PageTitle } from '../components';

export function Login() {
  const { account, checking, signIn } = useAuth();
  const location = useLocation();
  const [params, setParams] = useSearchParams();
  const create = params.has('new');
  const [email, setEmail] = useState('');
  const [password, setPassword] = useState('');
  const [show, setShow] = useState(false);
  const [error, setError] = useState<Error | null>(null);
  const [busy, setBusy] = useState(false);

  if (checking) return null;
  if (account) {
    const from = (location.state as { from?: string } | null)?.from;
    return <Navigate to={from && from !== '/login' ? from : '/'} replace />;
  }

  const submit = async (event: FormEvent) => {
    event.preventDefault();
    setBusy(true);
    setError(null);
    try {
      await signIn(email, password, create);
    } catch (err) {
      setError(err instanceof Error ? err : new Error(String(err)));
      setBusy(false);
    }
  };

  return (
    <div className="entry">
      <aside>
        <Link to="/" className="home" aria-label="Dibyt home">
          <Logo />
        </Link>
        <p className="entry-line">Your files stay on your own machines.</p>
        <p>
          This account keeps track of devices, collections, share links and transfers. File names and contents never
          reach it.
        </p>
      </aside>
      <main id="main">
        <PageTitle title={create ? 'Create account' : 'Sign in'} />
        <form onSubmit={(e) => void submit(e)} className="form">
          <label>
            Email
            <input type="email" autoComplete="email" required value={email} onChange={(e) => setEmail(e.target.value)} />
          </label>
          <label>
            Password
            <input
              type={show ? 'text' : 'password'}
              autoComplete={create ? 'new-password' : 'current-password'}
              required
              minLength={create ? 12 : 1}
              value={password}
              onChange={(e) => setPassword(e.target.value)}
              aria-describedby={create ? 'password-help' : undefined}
            />
          </label>
          {create && (
            <p id="password-help" className="small muted">
              At least 12 characters.
            </p>
          )}
          <label className="inline">
            <input type="checkbox" checked={show} onChange={(e) => setShow(e.target.checked)} />
            Show what I type
          </label>
          {error && <ErrorBox error={error} />}
          <button type="submit" className="primary" disabled={busy}>
            {busy ? 'Please wait…' : create ? 'Create account' : 'Sign in'}
          </button>
        </form>
        <p className="switch">
          {create ? 'Already have an account?' : 'New here?'}{' '}
          <button
            type="button"
            className="link"
            onClick={() => {
              setError(null);
              setParams(create ? {} : { new: '' }, { replace: true, state: location.state });
            }}
          >
            {create ? 'Sign in instead' : 'Create an account'}
          </button>
        </p>
      </main>
    </div>
  );
}
