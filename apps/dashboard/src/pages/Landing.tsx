import { useEffect, useReducer } from 'react';
import { Link } from 'react-router';
import screenshot from '../assets/transfer.png';
import { Logo } from '../components';

const SOURCE = 'https://github.com/Raj-Patel7807/dibyt';

/** What a visitor sees at "/" before signing in. */
export function Landing() {
  useEffect(() => {
    document.title = 'Dibyt - Move data. Recover by design.';
  }, []);
  return (
    <div className="landing">
      <a className="skip" href="#main">
        Skip to content
      </a>
      <div className="hero">
        <header className="site-head">
          <Logo />
          <nav aria-label="Site">
            <a href="#how">How it works</a>
            <a href="#privacy">What the cloud sees</a>
            <a href={SOURCE}>Source code</a>
          </nav>
          <Link to="/login" className="button">
            Sign in
          </Link>
        </header>
        <div className="hero-body">
          <div>
            <h1>Move data. Recover by design.</h1>
            <p>
              Dibyt sends folders directly from one computer to another over an encrypted connection. If the connection
              drops, the download continues from the blocks already on disk instead of starting again.
            </p>
            <div className="actions">
              <Link to="/login?new" className="button primary">
                Create an account
              </Link>
              <a href={`${SOURCE}#readme`} className="button">
                Use it without one
              </a>
            </div>
          </div>
          <Simulation />
        </div>
      </div>

      <main id="main" tabIndex={-1}>
        <section id="how" aria-labelledby="how-title" className="band">
          <h2 id="how-title">Publish, share, fetch</h2>
          <ol className="steps">
            <li>
              <h3>Publish a folder</h3>
              <p>The agent on your machine records every file with its size and SHA-256 checksum. Nothing is uploaded.</p>
              <pre tabIndex={0}>
                <code>dibyt publish --path ./maps --name maps</code>
              </pre>
            </li>
            <li>
              <h3>Create a share link</h3>
              <p>Choose when it expires and how many downloads it allows. You can revoke it at any time.</p>
              <pre tabIndex={0}>
                <code>https://your-cloud/share#dsh_…</code>
              </pre>
            </li>
            <li>
              <h3>The receiver fetches it</h3>
              <p>Their agent downloads straight from your machine. A file appears only after its checksum matches.</p>
              <pre tabIndex={0}>
                <code>dibyt fetch --share &lt;link&gt; --dest ./maps</code>
              </pre>
            </li>
          </ol>
        </section>

        <section aria-labelledby="see-title" className="band product">
          <div>
            <h2 id="see-title">Follow every transfer</h2>
            <p>
              See which devices are online, how far each download is, and pause, resume or cancel it from the browser. A
              command counts as done only when the agent confirms it.
            </p>
          </div>
          <img
            src={screenshot}
            width={1440}
            height={900}
            loading="lazy"
            alt="A transfer in the Dibyt dashboard: 47 percent received, with checked, stored and missing blocks, speed and controls"
          />
        </section>

        <section id="privacy" aria-labelledby="privacy-title" className="band">
          <h2 id="privacy-title">The cloud coordinates. It never carries your files.</h2>
          <div className="compare">
            <div>
              <h3>What the cloud stores</h3>
              <ul>
                <li>Your email, and a salted hash of your password</li>
                <li>Device names, online state and the address receivers connect to</li>
                <li>Collection names, file counts and total sizes</li>
                <li>Share link limits and transfer progress</li>
              </ul>
            </div>
            <div>
              <h3>What stays on your machines</h3>
              <ul>
                <li>The files themselves</li>
                <li>File names, folder structure and checksums</li>
                <li>The private key that identifies your agent</li>
                <li>Access tokens for direct downloads</li>
              </ul>
            </div>
          </div>
          <p className="muted">
            The cloud is optional. Agents can also publish and fetch on a local network with an access token and no account.
          </p>
        </section>

        <section aria-labelledby="limits-title" className="band">
          <h2 id="limits-title">Before you start</h2>
          <dl className="limits">
            <dt>Both machines must be on</dt>
            <dd>Files come from the publisher's computer, so it has to be running while someone downloads.</dd>
            <dt>The publisher must be reachable</dt>
            <dd>Receivers connect to it directly. Behind a home router you need a forwarded port or a VPN.</dd>
            <dt>Linux x86_64 for now</dt>
            <dd>That is the platform that is tested and packaged. Windows builds exist but are not supported yet.</dd>
          </dl>
        </section>
      </main>

      <footer className="site-foot">
        <Logo />
        <p>Open source under the Apache 2.0 license.</p>
        <nav aria-label="Footer">
          <a href={SOURCE}>Source code</a>
          <a href={`${SOURCE}/tree/main/docs`}>Documentation</a>
          <Link to="/login">Sign in</Link>
        </nav>
      </footer>
    </div>
  );
}

// ---- The simulation ----------------------------------------------------------------
// Shows the resume rules on three made-up files: blocks are stored as they arrive, a
// file counts as checked only when all its blocks are there, and a lost connection
// keeps what is stored.

const FILES = [
  { name: 'elevation.tif', blocks: 84 },
  { name: 'roads.gpkg', blocks: 60 },
  { name: 'places.csv', blocks: 48 },
];
const TOTAL = FILES.reduce((sum, f) => sum + f.blocks, 0);
const AUTO_CUT = 118;
const CUT_TICKS = 32; // how long the first, automatic cut lasts

interface Sim {
  stored: number;
  cut: boolean;
  /** Ticks until the automatic cut ends; null for a cut the visitor made. */
  waiting: number | null;
  autoCutDone: boolean;
}
const START: Sim = { stored: 0, cut: false, waiting: null, autoCutDone: false };

function reducer(s: Sim, action: 'tick' | 'toggle' | 'restart'): Sim {
  if (action === 'restart') return { ...START, autoCutDone: true };
  if (action === 'toggle') return { ...s, cut: !s.cut, waiting: null, autoCutDone: true };
  if (s.cut) {
    if (s.waiting === null) return s;
    return s.waiting > 1 ? { ...s, waiting: s.waiting - 1 } : { ...s, cut: false, waiting: null };
  }
  const stored = Math.min(TOTAL, s.stored + 1);
  if (!s.autoCutDone && stored >= AUTO_CUT) return { stored, cut: true, waiting: CUT_TICKS, autoCutDone: true };
  return { ...s, stored };
}

export function Simulation() {
  const still = typeof matchMedia === 'function' && matchMedia('(prefers-reduced-motion: reduce)').matches;
  const [s, send] = useReducer(reducer, still ? { ...START, stored: AUTO_CUT, cut: true, autoCutDone: true } : START);
  const done = s.stored >= TOTAL;
  const running = !s.cut && !done;

  useEffect(() => {
    if (!running && s.waiting === null) return;
    const timer = setInterval(() => send('tick'), 60);
    return () => clearInterval(timer);
  }, [running, s.waiting === null]);

  let first = 0;
  return (
    <figure className={s.cut ? 'sim cut' : 'sim'}>
      <div className="sim-head">
        <strong>
          {done ? 'Complete, every file checked' : s.cut ? 'Connection lost, nothing thrown away' : 'Receiving blocks'}
        </strong>
        <span>{Math.floor((s.stored / TOTAL) * 100)}%</span>
      </div>
      <div className="sim-files">
        {FILES.map((file) => {
          const start = first;
          first += file.blocks;
          const have = Math.max(0, Math.min(file.blocks, s.stored - start));
          const complete = have === file.blocks;
          return (
            <div key={file.name}>
              <div className="sim-name">
                <span>{file.name}</span>
                <span>{complete ? 'checked' : have > 0 ? `${have} of ${file.blocks} blocks` : 'waiting'}</span>
              </div>
              <div className="blocks map" aria-hidden="true">
                {Array.from({ length: file.blocks }, (_, i) => (
                  <i key={i} className={complete ? 'v' : i < have ? 's' : undefined} />
                ))}
              </div>
            </div>
          );
        })}
      </div>
      <figcaption>
        <button type="button" onClick={() => send(done ? 'restart' : 'toggle')}>
          {done ? 'Run it again' : s.cut ? 'Reconnect' : 'Cut the connection'}
        </button>
        <span>A simulation in your browser. No data is moved.</span>
      </figcaption>
    </figure>
  );
}
