// SPDX-License-Identifier: GPL-3.0-or-later
// The upgrade against a small copy of Cloudflare: a real SQLite database, and the real worker.js.
import assert from "node:assert/strict";
import { DatabaseSync } from "node:sqlite";
import { beforeEach, test } from "node:test";

import { migrations, settings, upgrade } from "./upgrade.mjs";
import worker from "./worker.js";

const OLD = "0123456789abcdef0123456789abcdef";
let db, saved, calls, breaks, said, running;

const all = (sql, values = []) => {
    if (values.length || /^SELECT/.test(sql)) return db.prepare(sql).all(...values);
    db.exec(sql);
    return [];
};
const env = {
    DB: { prepare: (sql) => ({ bind: (...values) => ({
        run: async () => db.prepare(sql).run(...values), first: async () => db.prepare(sql).get(...values) ?? null,
    }) }) },
    LIMIT: { limit: async () => ({ success: true }) },
};

// What the program of version 1.0.2 did with the database.
function before(path, body) {
    if (path === "/v1/report") {
        db.prepare("INSERT OR IGNORE INTO reports (code, day, version, system) VALUES (?, 20814, ?, ?)")
            .run(body.code, body.version, body.system);
    } else {
        db.prepare("DELETE FROM reports WHERE code = ?").run(body.codes[0]);
    }
    return new Response(null, { status: 204 });
}

async function cloudflare(url, options) {
    const { pathname, host } = new URL(url);
    if (host === settings().host) {
        if (running === "new" && breaks === "program") return new Response(null, { status: 500 });
        return running === "new" ? worker.fetch(new Request(url, options), env) : before(pathname, JSON.parse(options.body));
    }
    const step = `${options.method} ${pathname.split("/").slice(-2).join("/")}`;
    calls.push(step);
    const ok = (result) => Response.json({ success: true, result });
    if (pathname.endsWith("/zones")) return ok([{ account: { id: "account" } }]);
    if (pathname.endsWith("/bookmark")) {
        saved = true;
        return ok({ bookmark: "here" });
    }
    if (pathname.endsWith("/restore")) return ok({});
    if (pathname.endsWith("/deployments")) {
        if (options.method === "POST") running = JSON.parse(options.body).versions[0].version_id;
        return ok({ deployments: [{ versions: [{ version_id: "old", percentage: 100 }] }] });
    }
    if (options.method === "PUT") {
        running = "new";
        return ok({});
    }
    const { sql, params } = JSON.parse(options.body);
    if (breaks === "database" && sql.includes("reports_new")) {
        return Response.json({ success: false, errors: [{ message: "no such luck" }] });
    }
    if (breaks === "rows" && sql.includes("reports_new")) db.exec("DELETE FROM reports");
    return ok([{ results: all(sql, params) }]);
}

const run = (go = true) => upgrade({
    token: "t", go, get: cloudflare, say: (line) => said.push(line), checks: { tries: 1, wait: 0 },
});
const codes = () => db.prepare("SELECT code FROM reports").all().map((row) => row.code);

beforeEach(() => {
    db = new DatabaseSync(":memory:");
    db.exec(migrations()[0].sql);   // as the server was set up for 1.0.2: without a list of migrations
    db.exec(`INSERT INTO reports (code, day, version, system) VALUES ('${OLD}', 20814, '1.0.2', 'Windows')`);
    [calls, said, breaks, running, saved] = [[], [], "", "old", false];
});

test("without --go it only looks", async () => {
    await run(false);
    assert.match(said[0], /^1 reports\. Database steps to do: 0001_reports\.sql, 0002/);
    assert.ok(calls.every((step) => step === "GET v4/zones" || step.endsWith("/query")), calls.join());
    assert.equal(db.prepare("SELECT count(*) AS n FROM sqlite_master WHERE name = 'd1_migrations'").get().n, 0);
});

test("upgrades, keeps the reports, and has nothing to do the second time", async () => {
    await run();
    assert.deepEqual([running, codes()], ["new", [OLD]]);   // and the check's own report is gone
    assert.ok(saved);
    said = [];
    await run();
    assert.match(said[0], /to do: none/);
});

test("goes back to the save point when the database step fails, or loses reports", async () => {
    for (breaks of ["database", "rows"]) {
        calls = [];
        await assert.rejects(run(), /back at its save point.*(no such luck|0 of 1 reports)/);
        assert.equal(calls.at(-1), "POST time_travel/restore");
        assert.equal(running, "old");
    }
});

test("goes back to the last program when the new one does not work", async () => {
    breaks = "program";
    await assert.rejects(run(), /last version of the program runs again.*report 500/);
    assert.deepEqual([running, codes()], ["old", [OLD]]);
});

test("changes nothing when the server did not work before", async () => {
    [breaks, running] = ["program", "new"];
    await assert.rejects(run(), /check failed/);
    assert.ok(!calls.some((step) => /^(PUT|POST).*(scripts|deployments|restore)/.test(step)));
    assert.equal(db.prepare("SELECT count(*) AS n FROM sqlite_master WHERE name = 'days'").get().n, 0);
});
