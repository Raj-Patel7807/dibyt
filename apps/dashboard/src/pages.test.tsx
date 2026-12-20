import { act, cleanup, render, screen, waitFor, within } from '@testing-library/react';
import userEvent from '@testing-library/user-event';
import { MemoryRouter } from 'react-router';
import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import { Api } from './api';
import { App } from './App';
import { AuthProvider } from './auth';
import { device, installFakeCloud, memoryStorage, transfer, type FakeState } from './test/fakeCloud';

let cloud: FakeState;

beforeEach(() => {
  cloud = installFakeCloud();
});
afterEach(cleanup);

async function renderApp(path: string, { signedIn = true } = {}) {
  const storage = memoryStorage();
  const api = new Api('', storage);
  if (signedIn) await api.login('me@example.com', 'correct horse battery staple');
  render(
    <MemoryRouter initialEntries={[path]}>
      <AuthProvider api={api}>
        <App />
      </AuthProvider>
    </MemoryRouter>,
  );
  return { api, storage };
}

describe('sign in and protected routes', () => {
  it('sends a visitor to sign in, then back to the page they asked for', async () => {
    await renderApp('/devices', { signedIn: false });
    const user = userEvent.setup();
    expect(await screen.findByRole('heading', { name: 'Sign in' })).toBeTruthy();
    await user.type(screen.getByLabelText('Email'), 'me@example.com');
    await user.type(screen.getByLabelText('Password'), 'wrong password');
    await user.click(screen.getByRole('button', { name: 'Sign in' }));
    expect((await screen.findByRole('alert')).textContent).toContain('wrong email or password');

    await user.clear(screen.getByLabelText('Password'));
    await user.type(screen.getByLabelText('Password'), 'correct horse battery staple');
    await user.click(screen.getByRole('button', { name: 'Sign in' }));
    expect(await screen.findByRole('heading', { name: 'Devices' })).toBeTruthy();
    expect(screen.getByRole('navigation', { name: 'Main' })).toBeTruthy();
    expect(screen.getByRole('link', { name: 'Devices' }).className).toContain('active');
  });

  it('signing out returns to the sign-in page and ends the session', async () => {
    const { storage } = await renderApp('/');
    await userEvent.setup().click(await screen.findByRole('button', { name: 'Sign out' }));
    expect(await screen.findByRole('heading', { name: 'Sign in' })).toBeTruthy();
    expect(storage.getItem('dibyt.refresh_token')).toBeNull();
    expect(cloud.requests.some((r) => r.path === '/auth/logout')).toBe(true);
  });
});

describe('product page', () => {
  it('shows visitors the product page at / with a way to sign in, and signs up from it', async () => {
    await renderApp('/', { signedIn: false });
    expect(screen.getByRole('heading', { level: 1, name: 'Move data. Recover by design.' })).toBeTruthy();
    expect(screen.getByText('A simulation in your browser. No data is moved.')).toBeTruthy();
    await userEvent.setup().click(screen.getByRole('link', { name: 'Create an account' }));
    expect(await screen.findByRole('heading', { name: 'Create account' })).toBeTruthy();
  });

  it('the simulation keeps its blocks while the connection is cut', async () => {
    await renderApp('/', { signedIn: false });
    const user = userEvent.setup();
    const percent = () => screen.getByText(/^\d+%$/).textContent;
    await waitFor(() => expect(percent()).not.toBe('0%'));
    await user.click(screen.getByRole('button', { name: 'Cut the connection' }));
    const stopped = percent();
    await new Promise((resolve) => setTimeout(resolve, 200));
    expect(percent()).toBe(stopped);
    expect(screen.getByText('Connection lost, nothing thrown away')).toBeTruthy();
    await user.click(screen.getByRole('button', { name: 'Reconnect' }));
    await waitFor(() => expect(percent()).not.toBe(stopped));
  });
});

describe('overview and devices', () => {
  it('shows counts and online state taken from the API', async () => {
    cloud.devices[1] = device({ id: 'dev_01RECEIVER00000000000000000', name: 'laptop', online: false, last_seen_at: null });
    cloud.transfers.push(transfer(), transfer({ id: 'trf_01DONE000000000000000000000', state: 'completed' }));
    await renderApp('/');
    const summary = await screen.findByRole('region', { name: 'Summary' });
    expect(within(summary).getByText('Devices online').nextSibling?.textContent).toBe('1 of 2');
    expect(within(summary).getByText('Transfers in progress').nextSibling?.textContent).toBe('1');
    expect(screen.getAllByText('Offline').length).toBeGreaterThan(0);
  });

  it('revoking a device asks first and calls the API', async () => {
    await renderApp('/devices');
    const user = userEvent.setup();
    const rows = await screen.findAllByRole('row');
    await user.click(within(rows[1]).getByRole('button', { name: 'Revoke' }));
    const dialog = screen.getByRole('dialog', { name: 'Revoke build-server?' });
    await user.click(within(dialog).getByRole('button', { name: 'Go back' }));
    expect(cloud.requests.some((r) => r.path.endsWith('/revoke'))).toBe(false);

    await user.click(within(rows[1]).getByRole('button', { name: 'Revoke' }));
    await user.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Revoke device' }));
    await waitFor(() => expect(cloud.requests.some((r) => r.path === '/devices/dev_01PUBLISHER0000000000000000/revoke')).toBe(true));
    expect(await screen.findByText('Revoked')).toBeTruthy();
  });

  it('shows the data address and the TLS fingerprint receivers pin', async () => {
    cloud.devices[1] = device({ id: 'dev_01RECEIVER00000000000000000', name: 'laptop', data_endpoint: null,
                                data_fingerprint: null });
    await renderApp('/devices');
    const rows = await screen.findAllByRole('row');
    expect(within(rows[1]).getByText('203.0.113.7:9080', { exact: false })).toBeTruthy();
    expect(within(rows[1]).getByTitle(`sha256:${'ab'.repeat(32)}`)).toBeTruthy();
    expect(within(rows[1]).getByRole('button', { name: 'Copy fingerprint' })).toBeTruthy();
    expect(within(rows[2]).getByText('Not set')).toBeTruthy();
    expect(within(rows[2]).queryByRole('button', { name: 'Copy fingerprint' })).toBeNull();
  });

  it('shows an error with a retry when the API fails', async () => {
    cloud.failing.add('/devices');
    await renderApp('/devices');
    const alert = await screen.findByRole('alert');
    expect(alert.textContent).toContain('internal error');
    cloud.failing.clear();
    await userEvent.setup().click(within(alert).getByRole('button', { name: 'Try again' }));
    expect(await screen.findByText('build-server')).toBeTruthy();
  });

  it('shows an offline banner when the browser goes offline', async () => {
    await renderApp('/');
    await screen.findByRole('region', { name: 'Summary' });
    Object.defineProperty(navigator, 'onLine', { configurable: true, value: false });
    act(() => {
      window.dispatchEvent(new Event('offline'));
    });
    expect(screen.getByText(/You are offline/)).toBeTruthy();
    Object.defineProperty(navigator, 'onLine', { configurable: true, value: true });
  });
});

describe('transfer controls', () => {
  it('offers only commands valid for the state, asks first, and shows pending until the agent confirms', async () => {
    cloud.transfers.push(transfer({ state: 'paused' }));
    await renderApp('/transfers/trf_01DOWNLOAD00000000000000000');
    const user = userEvent.setup();
    const controls = await screen.findByRole('region', { name: 'Controls' });
    const labels = within(controls).getAllByRole('button').map((b) => b.textContent);
    expect(labels).toEqual(['Resume', 'Cancel']);

    await user.click(within(controls).getByRole('button', { name: 'Resume' }));
    const dialog = screen.getByRole('dialog', { name: 'Resume this transfer?' });
    expect(dialog.textContent).toContain('only done when the agent confirms');
    await user.click(within(dialog).getByRole('button', { name: 'Resume' }));
    expect(await screen.findByText('Resume sent. Waiting for the device.')).toBeTruthy();
    const post = cloud.requests.find((r) => r.method === 'POST' && r.path.endsWith('/commands'));
    expect(post?.body).toEqual({ type: 'resume' });

    // While the command is open, no second command can be sent.
    await waitFor(() => expect(within(controls).getByRole('button', { name: 'Resume' }).hasAttribute('disabled')).toBe(true));
    expect(screen.getByText('not confirmed yet')).toBeTruthy();

    // The agent acknowledges: the page shows it as confirmed on its next refresh.
    cloud.commands[0].state = 'acknowledged';
    cloud.transfers[0].state = 'transferring';
    expect(await screen.findByText('Confirmed by the agent', {}, { timeout: 5000 })).toBeTruthy();
    expect(screen.queryByText('not confirmed yet')).toBeNull();
    expect(screen.getByText('Resume sent. Confirmed by the agent.')).toBeTruthy();
  });

  it('shows no controls for a finished transfer and explains a refused command', async () => {
    cloud.transfers.push(transfer({ state: 'completed' }));
    cloud.commands.push({
      id: 'cmd_01OLD0000000000000000000000',
      type: 'pause',
      transfer_id: 'trf_01DOWNLOAD00000000000000000',
      state: 'rejected',
      created_at: new Date().toISOString(),
      expires_at: new Date().toISOString(),
      delivered_at: null,
      acknowledged_at: null,
      finished_at: null,
      result: { code: 'not_applicable', message: 'the transfer already finished' },
    });
    await renderApp('/transfers/trf_01DOWNLOAD00000000000000000');
    expect(await screen.findByText('No commands apply to a completed transfer.')).toBeTruthy();
    expect(await screen.findByText('Refused by the agent')).toBeTruthy();
    expect(screen.getByText('the transfer already finished')).toBeTruthy();
  });

  it('names the publisher of a transfer whose agent did not report a source device', async () => {
    cloud.transfers.push(
      transfer({ source_device_id: null }),
      transfer({ id: 'trf_01FOREIGN000000000000000000', collection_id: 'col_01SOMEONEELSE0000000000000', source_device_id: null }),
    );
    await renderApp('/transfers');
    const own = (await screen.findByRole('link', { name: 'dataset' })).closest('tr') as HTMLElement;
    expect(within(own).getByText('build-server')).toBeTruthy();
    expect(await screen.findByText('Another account')).toBeTruthy();
  });

  it('counts stored blocks of unfinished files as progress', async () => {
    cloud.transfers.push(transfer({ bytes_verified: 0, bytes_durable: 600, files_verified: 0 }));
    await renderApp('/transfers/trf_01DOWNLOAD00000000000000000');
    expect((await screen.findByRole('progressbar')).getAttribute('aria-valuenow')).toBe('60');
  });

  it('splits incoming and outgoing transfers by my devices', async () => {
    cloud.devices = [device({ id: 'dev_01RECEIVER00000000000000000', name: 'laptop' })];
    cloud.transfers.push(
      transfer(),
      transfer({ id: 'trf_01OUT0000000000000000000000', source_device_id: 'dev_01RECEIVER00000000000000000', destination_device_id: 'dev_01OTHER' }),
    );
    await renderApp('/transfers');
    const user = userEvent.setup();
    await screen.findAllByRole('row');
    await user.click(screen.getByRole('tab', { name: 'Outgoing' }));
    await waitFor(() => expect(screen.getAllByRole('row')).toHaveLength(2));
    expect(screen.getByRole('tab', { name: 'Outgoing' }).getAttribute('aria-selected')).toBe('true');
  });
});

describe('collections and shares', () => {
  it('prepares the publish command for a folder, quoted for the shell', async () => {
    await renderApp('/collections');
    const user = userEvent.setup();
    await user.click(await screen.findByRole('button', { name: 'Publish a folder' }));
    await user.type(screen.getByLabelText('Folder on the device'), "/srv/mum's photos");
    await user.type(screen.getByLabelText('Collection name'), 'photos');
    expect(screen.getByText(`dibyt publish --path '/srv/mum'\\''s photos' --name photos`)).toBeTruthy();
  });

  it('creates a share link shown once with the token in the fragment, then revokes it', async () => {
    await renderApp('/collections/col_01DATASET00000000000000000');
    const user = userEvent.setup();
    await user.click(await screen.findByRole('button', { name: 'Create share link' }));
    const form = screen.getByRole('form', { name: /New share link/ });
    await user.type(within(form).getByLabelText('Download limit'), '3');
    await user.click(within(form).getByLabelText('Only see the name and size'));
    await user.click(within(form).getByRole('button', { name: 'Create link' }));

    const link = (await screen.findByLabelText('Link')) as HTMLInputElement;
    expect(link.value).toBe(`${location.origin}/share#dsh_SECRETTOKEN`);
    const body = cloud.requests.find((r) => r.path.endsWith('/shares') && r.method === 'POST')?.body as Record<string, unknown>;
    expect(body).toMatchObject({ scope: 'view', require_login: false, max_downloads: 3 });
    expect(new Date(String(body.expires_at)).getTime()).toBeGreaterThan(Date.now() + 6 * 86_400_000);

    await user.click(screen.getByRole('button', { name: 'Done' }));
    expect(screen.queryByLabelText('Link')).toBeNull(); // the token is not shown again
    const table = await screen.findByRole('table', { name: 'Share links' });
    expect(within(table).getByText('View only')).toBeTruthy();
    expect(within(table).getByText('0 of 3')).toBeTruthy();
    await user.click(within(table).getByRole('button', { name: 'Revoke' }));
    await user.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Revoke link' }));
    expect(await within(table).findByText('Revoked')).toBeTruthy();
  });

  it('has no publish or upload control and explains an offline source', async () => {
    cloud.collections[0].source = { ...cloud.collections[0].source, online: false, stale: false };
    await renderApp('/collections/col_01DATASET00000000000000000');
    const availability = (await screen.findByText('Download availability')).nextElementSibling as HTMLElement;
    expect(within(availability).getByText('Offline', { selector: '.badge' })).toBeTruthy();
    expect(within(availability).getByText(/Files are unavailable until it is back/)).toBeTruthy();
    const buttons = screen.getAllByRole('button').map((b) => b.textContent ?? '');
    expect(buttons.filter((t) => /publish|upload/i.test(t))).toEqual(['Unpublish']);
    expect(document.querySelector('input[type="file"]')).toBeNull();
  });

  it('unpublishing asks first and then shows the collection as unpublished', async () => {
    await renderApp('/collections/col_01DATASET00000000000000000');
    const user = userEvent.setup();
    await user.click(await screen.findByRole('button', { name: 'Unpublish' }));
    await user.click(within(screen.getByRole('dialog')).getByRole('button', { name: 'Unpublish' }));
    const status = (await screen.findByText('Status')).nextElementSibling as HTMLElement;
    await waitFor(() => expect(status.textContent).toMatch(/^Unpublished/));
    expect(screen.queryByRole('button', { name: 'Create share link' })).toBeNull();
  });
});
