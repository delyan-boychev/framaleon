# The report server

A Cloudflare Worker that receives the reports users agreed to send, and keeps them in a D1 database for 90 days.
[PRIVACY.md](../PRIVACY.md) says what they hold.

| File | |
|---|---|
| `worker.js` | the server: `POST /v1/report` and `POST /v1/delete` |
| `migrations` | the database, step by step: a change is a new file, never a change to an old one |
| `wrangler.toml` | Cloudflare's settings |
| `upgrade.mjs` | upgrades the live server |
| `*.test.mjs` | the tests: `node --test server/*.test.mjs`, with Node 24 or newer |

To set up one of your own:

```sh
npx wrangler d1 create framaleon-reports --jurisdiction=eu   # the EU can only be chosen here
npx wrangler d1 migrations apply framaleon-reports --remote
npx wrangler deploy
```

Put your database's id and your address into `wrangler.toml` before the last two. Then build the app with
`-DFRAMALEON_REPORT_URL=https://your-address`. Without it, the app never asks and never sends anything.

## Upgrades

```sh
CLOUDFLARE_API_TOKEN=... node server/upgrade.mjs        # shows what it would do
CLOUDFLARE_API_TOKEN=... node server/upgrade.mjs --go
```

It makes a save point, changes the database, puts the new program online and sends it a test report. If a step fails, it goes
back to the save point or to the last program. The token needs the rights to edit D1 and Workers scripts, and to read the zone.

To change the database, add a file to `migrations`. The program that is online must keep working with it, so add columns first
and remove old ones one version later. Every morning GitHub sends the live server a test report and deletes it again
(`.github/workflows/report-server.yml`).
