// SPDX-License-Identifier: GPL-3.0-or-later
// node --test server/*.test.mjs       (Node 24 or newer: it has SQLite, which D1 is made of)
import assert from "node:assert/strict";
import { readdirSync, readFileSync } from "node:fs";
import { DatabaseSync } from "node:sqlite";
import { beforeEach, test } from "node:test";

import worker from "./worker.js";

const CODE = "0123456789abcdef0123456789abcdef";
const REPORT = { code: CODE, version: "1.0.2", system: "Linux" };
const MIGRATIONS = new URL("migrations/", import.meta.url);
const migrate = (name) => db.exec(readFileSync(new URL(name, MIGRATIONS), "utf8"));
let db, env, allowed;

beforeEach(() => {
    db = new DatabaseSync(":memory:");
    readdirSync(MIGRATIONS).sort().forEach(migrate);
    allowed = true;
    env = {
        DB: { prepare: (sql) => ({ bind: (...values) => ({
            run: async () => db.prepare(sql).run(...values), first: async () => db.prepare(sql).get(...values) ?? null,
        }) }) },
        LIMIT: { limit: async () => ({ success: allowed }) },
    };
});

const rows = () => db.prepare("SELECT * FROM reports").all();
const send = async (path, body, method = "POST") => (await worker.fetch(new Request("https://reports.example" + path, {
    method, headers: { "cf-connecting-ip": "203.0.113.7" },
    body: method === "POST" ? (typeof body === "string" ? body : JSON.stringify(body)) : undefined,
}), env)).status;

test("keeps known fields only, and nothing about the sender", async () => {
    assert.equal(await send("/v1/report", {
        ...REPORT, name: "Anna", problem: "x".repeat(900), speed: { gpu_ms: 14.2, stalls: "many", place: "home" },
        computer: { graphics_card: "GTX 1650", user: "anna" }, settings: ["odd"], state: { sound: "blocked", seat: "sofa" },
    }), 204);
    const [row] = rows();
    assert.deepEqual(JSON.parse(row.speed), { gpu_ms: 14.2 });
    assert.deepEqual(JSON.parse(row.computer), { graphics_card: "GTX 1650" });
    assert.deepEqual(JSON.parse(row.state), { sound: "blocked" });
    assert.equal(row.settings, null);
    assert.equal(row.problem.length, 300);
    assert.doesNotMatch(JSON.stringify(row).toLowerCase(), /anna|203\.0|home/);
});

test("refuses what is not a report", async () => {
    for (const body of ["", "junk", "[]", "null", "{}", { ...REPORT, code: "short" }, { ...REPORT, system: "Amiga" },
                        { ...REPORT, version: 5 }, { ...REPORT, extra: "x".repeat(17000) }, "x".repeat(200000)]) {
        assert.equal(await send("/v1/report", body), 400);
    }
    assert.equal(await send("/", REPORT), 404);
    const open = new Request("http://reports.example/v1/report", { method: "POST", body: JSON.stringify(REPORT) });
    assert.equal((await worker.fetch(open, env)).status, 403);
    assert.equal(await send("/v1/report", null, "GET"), 405);
    allowed = false;
    assert.equal(await send("/v1/report", REPORT), 429);
    assert.equal(rows().length, 0);
});

test("a second report with the same code changes nothing", async () => {
    await send("/v1/report", { ...REPORT, problem: "first" });
    assert.equal(await send("/v1/report", { ...REPORT, problem: "second" }), 204);
    assert.deepEqual(rows().map((row) => row.problem), ["first"]);
});

test("deletes by code", async () => {
    const other = "f".repeat(32);
    await send("/v1/report", REPORT);
    await send("/v1/report", { ...REPORT, code: other });
    assert.equal(await send("/v1/delete", { codes: ["%"] }), 400);
    assert.equal(await send("/v1/delete", { codes: "all" }), 400);
    assert.equal(rows().length, 2);
    assert.equal(await send("/v1/delete", { codes: [CODE] }), 204);
    assert.deepEqual(rows().map((row) => row.code), [other]);
});

test("deletes reports after 90 days", async () => {
    const day = Math.floor(Date.now() / 86400000);
    for (const [i, age] of [0, 90, 91, 400].entries()) {
        db.prepare("INSERT INTO reports (code, day, version, system) VALUES (?, ?, '1', 'Linux')").run(String(i).repeat(32), day - age);
    }
    await worker.scheduled({}, env);
    assert.deepEqual(rows().map((row) => day - row.day), [0, 90]);
    assert.equal(db.prepare("SELECT count(*) AS n FROM days").get().n, 2);
});

test("a flood ends at the day's limit, and deleting still works", async () => {
    await send("/v1/report", REPORT);
    db.exec("UPDATE days SET reports = 5000");
    assert.equal(await send("/v1/report", { ...REPORT, code: "e".repeat(32) }), 503);
    assert.equal(rows().length, 1);
    assert.equal(await send("/v1/delete", { codes: [CODE] }), 204);
    assert.equal(rows().length, 0);
});

test("says so when the database fails", async () => {
    db.close();
    assert.equal(await send("/v1/report", REPORT), 503);
    assert.equal(await send("/v1/delete", { codes: [CODE] }), 503);
});

test("the table itself refuses what is no report", () => {
    const insert = (code, system, speed) => db.prepare(
        "INSERT INTO reports (code, day, version, system, speed) VALUES (?, 20814, '1.1.0', ?, ?)").run(code, system, speed);
    assert.throws(() => insert("short", "Linux", null));
    assert.throws(() => insert(CODE, "Amiga", null));
    assert.throws(() => insert(CODE, "Linux", "no json"));
    insert(CODE, "Linux", "{}");
});

test("a new version of the database keeps the old reports", () => {
    db = new DatabaseSync(":memory:");
    migrate("0001_reports.sql");
    db.exec(`INSERT INTO reports VALUES ('${CODE}', 20814, '1.0.2', 'Windows', 'it broke', '{}', NULL, '{"system": "11"}')`);
    migrate("0002_strict.sql");
    const [row] = rows();
    assert.deepEqual([row.code, row.problem, row.state, row.computer], [CODE, "it broke", null, '{"system": "11"}']);
    assert.deepEqual({ ...db.prepare("SELECT * FROM days").get() }, { day: 20814, reports: 1 });
});
