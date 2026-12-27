# The report server

A Cloudflare Worker that receives the reports users agreed to send, and keeps them in a D1 database for 90 days.
[PRIVACY.md](../PRIVACY.md) says what they hold.

| File | |
|---|---|
| `worker.js` | the server: `POST /v1/report` and `POST /v1/delete` |
| `schema.sql` | the database |
| `wrangler.toml` | Cloudflare's settings |
| `worker.test.mjs` | its tests: `node --test server/*.test.mjs`, with Node 24 or newer |

To set up one of your own:

```sh
npx wrangler d1 create framaleon-reports --jurisdiction=eu   # the EU can only be chosen here
npx wrangler d1 execute framaleon-reports --remote --file schema.sql
npx wrangler deploy
```

A database from before version 1.0.3 needs one more column:
`npx wrangler d1 execute framaleon-reports --remote --command "ALTER TABLE reports ADD COLUMN state TEXT"`.

Put your database's id and your address into `wrangler.toml` before the last two. Then build the app with
`-DFRAMALEON_REPORT_URL=https://your-address`. Without it, the app never asks and never sends anything.
