import { Navigate, Route, Routes, useLocation } from 'react-router';
import { useAuth } from './auth';
import { Empty, ErrorBox, Layout, Loading, PageTitle } from './components';
import { Activity } from './pages/Activity';
import { CollectionDetail, Collections } from './pages/Collections';
import { Devices } from './pages/Devices';
import { Landing } from './pages/Landing';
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

/**
 * Pages behind sign-in. A visitor sees the product page at "/"; any other address goes
 * to /login and comes back after signing in.
 */
function Protected() {
  const { account, checking, startError } = useAuth();
  const location = useLocation();
  if (checking) {
    return (
      <div className="standalone">
        <Loading />
      </div>
    );
  }
  if (!account && startError) {
    return (
      <main id="main" className="standalone">
        <ErrorBox error={new Error(startError)} retry={() => window.location.reload()} />
      </main>
    );
  }
  if (account) return <Layout />;
  if (location.pathname === '/') return <Landing />;
  return <Navigate to="/login" replace state={{ from: location.pathname + location.search }} />;
}

function NotFound() {
  return (
    <>
      <PageTitle title="Page not found" />
      <Empty title="Nothing is at this address">
        <p>The link may be old, or the address may have a typo.</p>
      </Empty>
    </>
  );
}
