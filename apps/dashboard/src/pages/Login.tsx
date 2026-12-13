import { useState, type FormEvent } from 'react';
import { useLocation, useNavigate } from 'react-router';
import { useAuth } from '../auth';
import { Logo, PageTitle } from '../components';

export function Login() {
  const { signIn } = useAuth();
  const navigate = useNavigate();
  const location = useLocation();
  const [create, setCreate] = useState(false);
  const [email, setEmail] = useState('');
  const [password, setPassword] = useState('');
  const [error, setError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);

  const submit = async (event: FormEvent) => {
    event.preventDefault();
    setBusy(true);
    setError(null);
    try {
      await signIn(email, password, create);
      const from = (location.state as { from?: string } | null)?.from;
      navigate(from && from !== '/login' ? from : '/', { replace: true });
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
      setBusy(false);
    }
  };

  return (
    <main id="main" className="login">
      <Logo />
      <PageTitle title={create ? 'Create account' : 'Sign in'} />
      <p className="muted">
        The Dibyt cloud keeps track of your devices, collections, share links and transfers. Your files stay on
        your own machines.
      </p>
      <form onSubmit={(e) => void submit(e)} className="card form">
        <label>
          Email
          <input type="email" autoComplete="email" required value={email} onChange={(e) => setEmail(e.target.value)} />
        </label>
        <label>
          Password
          <input
            type="password"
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
        {error && (
          <p className="banner error" role="alert">
            {error}
          </p>
        )}
        <button type="submit" className="primary" disabled={busy}>
          {busy ? 'Please wait…' : create ? 'Create account' : 'Sign in'}
        </button>
      </form>
      <button type="button" className="link" onClick={() => setCreate(!create)}>
        {create ? 'I already have an account' : 'Create a new account'}
      </button>
    </main>
  );
}
