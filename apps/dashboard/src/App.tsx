import { Navigate, Route, Routes, useLocation } from 'react-router';
import { useAuth } from './auth';
import { ErrorBox, Layout, PageTitle } from './components';
import { Activity } from './pages/Activity';
import { CollectionDetail, Collections } from './pages/Collections';
import { Devices } from './pages/Devices';
import { Login } from './pages/Login';
import { Overview } from './pages/Overview';
import { Settings } from './pages/Settings';
import { Shares } from './pages/Shares';
import { TransferDetail, Transfers } from './pages/Transfers';

export function App() {
  return (
    <Routes>
      <Route path="/login" element={<Login />} />
      <Route element={<Protected />}>
        <Route index element={<Overview />} />
        <Route path="devices" element={<Devices />} />
        <Route path="collections" element={<Collections />} />
        <Route path="collections/:id" element={<CollectionDetail />} />
        <Route path="shares" element={<Shares />} />
        <Route path="transfers" element={<Transfers />} />
        <Route path="transfers/:id" element={<TransferDetail />} />
        <Route path="activity" element={<Activity />} />
        <Route path="settings" element={<Settings />} />
        <Route path="*" element={<NotFound />} />
      </Route>
    </Routes>
  );
}

/** Pages behind sign-in. Without a session the browser goes to /login and comes back after. */
function Protected() {
  const { account, checking, startError } = useAuth();
  const location = useLocation();
  if (checking) {
    return (
      <p className="muted center" role="status">
        Loading…
      </p>
    );
  }
  if (!account && startError) {
    return (
      <main id="main" className="login">
        <ErrorBox error={new Error(startError)} retry={() => window.location.reload()} />
      </main>
    );
  }
  if (!account) return <Navigate to="/login" replace state={{ from: location.pathname + location.search }} />;
  return <Layout />;
}

function NotFound() {
  return (
    <>
      <PageTitle title="Page not found" />
      <p>This page does not exist.</p>
    </>
  );
}
