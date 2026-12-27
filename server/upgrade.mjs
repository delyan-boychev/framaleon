// SPDX-License-Identifier: GPL-3.0-or-later
// Upgrades the live report server, or shows how it is doing. Needs Node 24 or newer and a Cloudflare token.
//
//     CLOUDFLARE_API_TOKEN=... node server/upgrade.mjs          the state, and what an upgrade would do
//     CLOUDFLARE_API_TOKEN=... node server/upgrade.mjs --go     the upgrade
//
// An upgrade that fails goes back by itself: the database to its save point, or the program to its last version.
// A migration has to keep the last version of worker.js working, because that one runs until the new one is there.
import { readdirSync, readFileSync } from "node:fs";
import { pathToFileURL } from "node:url";

const HERE = new URL("./", import.meta.url);
const file = (name) => readFileSync(new URL(name, HERE), "utf8");

export function settings(toml = file("wrangler.toml")) {
    const get = (pattern) => toml.match(pattern)?.[1] ?? (() => { throw new Error(`wrangler.toml has no ${pattern}`); })();
    return {
        name: get(/^name = "(.+?)"/m), date: get(/^compatibility_date = "(.+?)"/m), host: get(/pattern = "(.+?)"/),
        database: get(/^database_id = "(.+?)"/m), namespace: get(/^namespace_id = "(.+?)"/m),
        limit: Number(get(/limit = (\d+)/)), period: Number(get(/period = (\d+)/)),
    };
}

export function migrations() {
    return readdirSync(new URL("migrations/", HERE)).filter((name) => name.endsWith(".sql")).sort()
        .map((name) => ({ name, sql: file(`migrations/${name}`) }));
}

// Sends a report and deletes it again: the program, the limit and the database all have to work for this.
export async function check(url, { get = fetch, tries = 6, wait = 5000 } = {}) {
    const code = Array.from(crypto.getRandomValues(new Uint8Array(16)), (byte) => byte.toString(16).padStart(2, "0")).join("");
    const post = async (path, body) => {
        for (let left = tries; ; --left) {
            const status = await get(url + path, { method: "POST", body: JSON.stringify(body) })
                .then((answer) => answer.status, () => 0);
            if (status === 204 || left <= 1) return status;
            await new Promise((done) => setTimeout(done, wait));
        }
    };
    const sent = await post("/v1/report", { code, version: "check", system: "Linux", state: { build: "check" } });
    const deleted = await post("/v1/delete", { codes: [code] });
    if (sent !== 204 || deleted !== 204) throw new Error(`The check failed: report ${sent}, delete ${deleted}`);
}

export async function upgrade({ token, go = false, get = fetch, say = console.log, checks = {} }) {
    const { name, date, host, database, namespace, limit, period } = settings();
    const api = async (method, path, body) => {
        const form = body instanceof FormData;
        const answer = await get("https://api.cloudflare.com/client/v4" + path, {
            method, body: form || body === undefined ? body : JSON.stringify(body),
            headers: { Authorization: `Bearer ${token}`, ...(form || body === undefined ? {} : { "Content-Type": "application/json" }) },
        });
        const { success, result, errors } = await answer.json();
        if (!success) throw new Error(`${method} ${path.replace(/[0-9a-f-]{32,}/g, "...")}: ${errors?.[0]?.message}`);
        return result;
    };
    const [zone] = await api("GET", `/zones?name=${host.split(".").slice(-2).join(".")}`);
    const db = `/accounts/${zone.account.id}/d1/database/${database}`;
    const program = `/accounts/${zone.account.id}/workers/scripts/${name}`;
    const query = async (sql, params = []) => (await api("POST", `${db}/query`, { sql, params }))[0].results;

    // The table that `wrangler d1 migrations apply` uses too.
    const known = (await query("SELECT name FROM sqlite_master WHERE name = 'd1_migrations'")).length > 0;
    const done = new Set(known ? (await query("SELECT name FROM d1_migrations")).map((row) => row.name) : []);
    const open = migrations().filter((step) => !done.has(step.name));
    const [{ reports }] = await query("SELECT count(*) AS reports FROM reports");
    say(`${reports} reports. Database steps to do: ${open.map((step) => step.name).join(", ") || "none"}`);
    if (!go) return;

    await check(`https://${host}`, { get, ...checks });
    say("The server works");
    const { bookmark } = await api("GET", `${db}/time_travel/bookmark`);
    say(`Save point of the database: ${bookmark}`);
    const [last] = (await api("GET", `${program}/deployments`)).deployments;

    try {
        await query("CREATE TABLE IF NOT EXISTS d1_migrations (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT UNIQUE, " +
                    "applied_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP NOT NULL)");
        for (const step of open) {
            await query(step.sql);
            await query("INSERT INTO d1_migrations (name) VALUES (?)", [step.name]);
            say(`Database: ${step.name}`);
        }
        const [after] = await query("SELECT count(*) AS reports FROM reports");
        if (after.reports < reports) throw new Error(`Only ${after.reports} of ${reports} reports are left`);
    } catch (error) {
        await api("POST", `${db}/time_travel/restore?bookmark=${encodeURIComponent(bookmark)}`);
        throw new Error(`The database is back at its save point, and nothing else has changed. ${error.message}`);
    }

    try {
        const form = new FormData();
        form.append("metadata", new Blob([JSON.stringify({
            main_module: "worker.js", compatibility_date: date, observability: { enabled: false },   // no logs: no addresses
            bindings: [{ type: "d1", name: "DB", id: database },
                       { type: "ratelimit", name: "LIMIT", namespace_id: namespace, simple: { limit, period } }],
        })], { type: "application/json" }));
        form.append("worker.js", new Blob([file("worker.js")], { type: "application/javascript+module" }), "worker.js");
        await api("PUT", program, form);
        await check(`https://${host}`, { get, ...checks });
    } catch (error) {
        await api("POST", `${program}/deployments`, { strategy: "percentage", versions: last.versions });
        throw new Error(`The last version of the program runs again, with the new database. ${error.message}`);
    }
    say("The new version works");
}

if (import.meta.url === pathToFileURL(process.argv[1] ?? "").href) {
    const token = process.env.CLOUDFLARE_API_TOKEN?.trim();
    try {
        if (process.argv.includes("--check")) await check(`https://${settings().host}`);
        else if (!token) throw new Error("CLOUDFLARE_API_TOKEN is not set");
        else await upgrade({ token, go: process.argv.includes("--go") });
    } catch (error) {
        console.error(error.message);
        process.exitCode = 1;
    }
}
