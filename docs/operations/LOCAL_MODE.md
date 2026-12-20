# Local and Self-Hosted Mode

Dibyt works without any cloud account. One machine publishes folders and runs
`dibyt-server`; other machines download with `dibyt fetch`. Everything below is covered by
the `test_local_mode` end-to-end test (Linux).

## 1. Set up the publishing machine

```bash
dibyt init                                  # creates ~/.dibyt (or $DIBYT_HOME, or --home <dir>)
dibyt config show
dibyt config set data_port 9080             # optional: change ports or the listen address
dibyt publish --path /data/datasets --name datasets
dibyt collections list
dibyt-server                                # foreground; Ctrl+C or SIGTERM stops it cleanly
```

`dibyt init` creates:

| File | Contents |
|---|---|
| `config` | Settings, one `key = value` per line |
| `token` | A random 64-character access token. Owner-only permissions on Linux/macOS. Keep it secret. |
| `dibyt.db` | SQLite database: published collections and where each transfer you started lives |
| `cloud_credential` | Only after `dibyt cloud link`: the device credential (owner-only) |

Running `dibyt init` again changes nothing. `publish` and `fetch` create the home if it is
missing.

## 2. Download on another machine

Give the recipient the collection ID and the token (for example in a file):

```bash
dibyt fetch --collection col_... --host 192.168.1.20 --port 9080 --token-file token.txt --dest ./downloads
dibyt transfers list
dibyt status --transfer trf_...
dibyt pause  --transfer trf_...     # also: resume, retry (failed only), cancel
```

`--dest` is optional for pause/resume/retry/cancel when the transfer was started from the
same agent home.

## 3. Settings and ports

| Setting | Default | Used for |
|---|---|---|
| `data_bind` | `127.0.0.1` | Data-plane listen address. Set `0.0.0.0` (or one LAN address) to serve other machines. |
| `data_port` | `9080` | Data plane (DFP/1 over TCP): file bytes |
| `api_port` | `9081` | Local HTTP API, always on `127.0.0.1` only |
| `api_origins` | `http://127.0.0.1:3000,http://localhost:3000` | Browser pages allowed to call the local API (exact origins, no `*`) |
| `cloud_url`, `cloud_device_id`, `cloud_ca_file` | empty | Optional cloud link, set by `dibyt cloud link` ([CLOUD.md](CLOUD.md)). Empty means local mode only |
| `source_token_file` | empty | Token file used when a cloud command resumes a download from a server |
| `advertise_endpoint` | empty | `host:port` where share receivers can reach this agent's data port; sent to the cloud in the heartbeat. Empty means share links answer "source unreachable" |

`dibyt-server` reads the settings when it starts; restart it after `dibyt config set`.
Command-line flags and environment variables (`DIBYT_DATA_PORT`, `DIBYT_DATA_BIND_ADDRESS`,
`DIBYT_DB_PATH`, `DIBYT_TOKEN_FILE`, `DIBYT_ACCESS_TOKEN`) override the home settings. With
`--db` or `DIBYT_DB_PATH` the home is not used: the local API starts only with `--api-port`, and cloud
sync is off (this is how the Docker image and the packaged service run). To use the cloud, run
`dibyt-server` with a home.

## 4. Firewall

- Open **only** the data port (default 9080/TCP) to the machines that should download, and
  only if `data_bind` is not loopback. DFP/1 runs inside TLS 1.3. `dibyt-server` prints a line
  `TLS fingerprint sha256:...` when it starts; receivers on other machines pass it with
  `dibyt fetch ... --fingerprint sha256:...`, and a server with another certificate is refused.
  The key and certificate are in `<home>/tls/` (the key is owner-only). Back them up with the home;
  if you delete them, a new fingerprint is made and receivers need the new one.
- Never open the API port. It listens on `127.0.0.1` only and refuses other addresses.

## 5. Local HTTP API

Base URL `http://127.0.0.1:<api_port>/api/v1`. Every request under `/api/v1` needs
`Authorization: Bearer <token from the token file>`. `GET /health` needs no token.

| Method and path | Result |
|---|---|
| `GET /api/v1/status` | Version, uptime, data-plane address, counts of collections and transfers |
| `GET /api/v1/collections?limit=&cursor=` | Published collections, newest first |
| `GET /api/v1/collections/{col_id}` | One collection and its current manifest (paths, sizes, SHA-256) |
| `GET /api/v1/transfers?limit=&cursor=` | Transfers started from this home, with durable progress |
| `GET /api/v1/transfers/{trf_id}` | One transfer |
| `POST /api/v1/transfers/{trf_id}/pause` | `200` + `"result":"applied"` if no process runs it; `202` + `"requested"` if a running process will act on it (poll the transfer to confirm) |
| `POST /api/v1/transfers/{trf_id}/cancel` | Same as pause; deletes partial files |

There is no API to publish, upload or delete: publishing is a local CLI action. Resume and
retry are CLI-only for now because they run a download in the calling process.

Protections: loopback-only listener; requests whose `Host` is not `127.0.0.1`, `localhost`
or `[::1]` get `403` (stops DNS-rebinding pages); requests with an `Origin` not listed in
`api_origins` get `403`; headers are limited to 16 KiB and bodies to 64 KiB; one request per
connection. Errors use `{"error":{"code","message","request_id"}}`.

## 6. Logs and status

`dibyt-server` writes to standard output and standard error; redirect them or let your
service manager collect them. Tokens are never printed. `dibyt status` shows the home, counts,
and whether the data port and the local API answer.

## 7. Running as a service

Only the foreground mode above is tested. `deploy/systemd/` and the Docker files exist but
the systemd unit has not been exercised in tests.

## 8. Backup and uninstall

- Back up the home folder (`config`, `token`, `dibyt.db`). Published files stay where they are;
  the database only records their paths and hashes.
- To uninstall: stop `dibyt-server`, delete the `dibyt` and `dibyt-server` binaries, delete the
  home folder (default `~/.dibyt`), and delete `.dibyt-staging` folders inside download
  destinations (they hold transfer state and partial files).
