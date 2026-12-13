import { createContext, useContext, useEffect, useMemo, useState, type ReactNode } from 'react';
import { Api, ApiError, type Account } from './api';

interface Auth {
  api: Api;
  account: Account | null;
  /** True while a saved session is being checked at start. */
  checking: boolean;
  /** Set when a saved session could not be checked (for example, the cloud is down). */
  startError: string | null;
  signIn: (email: string, password: string, create: boolean) => Promise<void>;
  signOut: () => Promise<void>;
}

const AuthContext = createContext<Auth | null>(null);

export function AuthProvider({ api, children }: { api: Api; children: ReactNode }) {
  const [account, setAccount] = useState<Account | null>(null);
  const [checking, setChecking] = useState(() => api.hasSession());
  const [startError, setStartError] = useState<string | null>(null);

  useEffect(() => {
    api.onSignedOut = () => setAccount(null);
    if (!api.hasSession()) return;
    api
      .me()
      .then(setAccount)
      .catch((err) => {
        if (!(err instanceof ApiError) || err.status !== 401) setStartError(err.message);
      })
      .finally(() => setChecking(false));
  }, [api]);

  const value = useMemo<Auth>(
    () => ({
      api,
      account,
      checking,
      startError,
      signIn: async (email, password, create) => {
        if (create) await api.register(email, password);
        else await api.login(email, password);
        setAccount(await api.me());
        setStartError(null);
      },
      signOut: async () => {
        await api.logout().catch(() => undefined);
        setAccount(null);
      },
    }),
    [api, account, checking, startError],
  );
  return <AuthContext.Provider value={value}>{children}</AuthContext.Provider>;
}

export function useAuth(): Auth {
  const auth = useContext(AuthContext);
  if (!auth) throw new Error('useAuth must be used inside AuthProvider');
  return auth;
}

export function useApi(): Api {
  return useAuth().api;
}
