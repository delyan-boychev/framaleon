// SPDX-License-Identifier: GPL-3.0-or-later
// Receives Framaleon's reports and keeps them for 90 days. PRIVACY.md tells users what this does: keep the two the same.

const KEEP_DAYS = 90;
const MAX_BYTES = 16 * 1024;
const MAX_CODES = 1000;
const MAX_A_DAY = 5000;   // of all reports, so that a flood cannot fill the database

// Everything a report may hold. Anything else is left out.
const FIELDS = {
    settings: {
        frame_generation: "boolean", motion_detail: "string", motion_detail_auto: "boolean", hud_protection: "boolean",
        hud_strength: "number", upscaling: "string", sharpening: "number", output_fps: "number", rife_precision: "string",
        delay_auto: "boolean", sync: "string", repeated_frames: "string",
    },
    state: {
        picture_now: "string", capture_mode: "string", sound: "string", full_screen: "boolean", refresh_hz: "number",
        build: "string", last_action: "string", camera_access: "string", microphone_access: "string",
        first_picture_s: "number", picture_stops: "number", picture_stopped_s: "number", picture_stop_reason: "string",
        solved_after_s: "number",
    },
    speed: {
        minutes: "number", source: "string", picture: "string", game_fps: "number", output_fps: "number", gpu_ms: "number",
        gpu_ms_slowest: "number", delay_ms: "number", delay_setting_ms: "number", frames_real: "number",
        frames_generated: "number", frames_late: "number", stalls: "number", refreshes_missed: "number",
        gpu_ms_frame_generation: "number", gpu_ms_hud: "number", gpu_ms_upscaling: "number", gpu_ms_at_start: "number",
        card_frames_lost: "number", card_frames_skipped: "number",
    },
    computer: {
        system: "string", processor: "string", processor_threads: "number", memory_gb: "number", graphics_card: "string",
        driver: "string", graphics_memory_gb: "number", screen: "string", refresh_hz: "number", capture_card: "string",
        capture_mode: "string",   // up to version 1.0.2; now in the state
    },
};

const today = () => Math.floor(Date.now() / 86400000);
const answer = (status) => new Response(null, { status });
const isCode = (code) => typeof code === "string" && /^[0-9a-f]{32}$/.test(code);
const isObject = (value) => typeof value === "object" && value !== null && !Array.isArray(value);

function text(value, longest) {
    return typeof value === "string" && value !== "" ? value.slice(0, longest) : null;
}

function section(name, given) {
    if (!isObject(given)) return null;
    const kept = {};
    for (const [key, type] of Object.entries(FIELDS[name])) {
        if (!Object.hasOwn(given, key) || typeof given[key] !== type) continue;
        kept[key] = type === "string" ? given[key].slice(0, 200) : given[key];
    }
    return Object.keys(kept).length ? JSON.stringify(kept) : null;
}

// The body as an object, or null when it is too large or no JSON object.
async function read(request) {
    if (!request.body) return null;
    const chunks = [];
    let bytes = 0;
    for await (const chunk of request.body) {
        bytes += chunk.byteLength;
        if (bytes > MAX_BYTES * 4) return null;
        chunks.push(chunk);
    }
    try {
        const body = JSON.parse(await new Blob(chunks).text());
        return isObject(body) ? { body, bytes } : null;
    } catch {
        return null;
    }
}

async function store(env, { body, bytes }) {
    const version = text(body.version, 20);
    const system = ["Windows", "macOS", "Linux"].includes(body.system) ? body.system : null;
    if (bytes > MAX_BYTES || !isCode(body.code) || !version || !system) return answer(400);
    const count = await env.DB.prepare("SELECT reports FROM days WHERE day = ?").bind(today()).first();
    if (count && count.reports >= MAX_A_DAY) return answer(503);
    await env.DB.prepare(
        "INSERT OR IGNORE INTO reports (code, day, version, system, problem, settings, state, speed, computer) " +
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
    ).bind(body.code, today(), version, system, text(body.problem, 300), section("settings", body.settings),
           section("state", body.state), section("speed", body.speed), section("computer", body.computer)).run();
    return answer(204);
}

async function remove(env, { body }) {
    if (!Array.isArray(body.codes) || body.codes.length > MAX_CODES || !body.codes.every(isCode)) return answer(400);
    await env.DB.prepare("DELETE FROM reports WHERE code IN (SELECT value FROM json_each(?))")
        .bind(JSON.stringify(body.codes)).run();
    return answer(204);
}

export default {
    async fetch(request, env) {
        const { pathname: path, protocol } = new URL(request.url);
        if (protocol !== "https:") return answer(403);
        if (path !== "/v1/report" && path !== "/v1/delete") return answer(404);
        if (request.method !== "POST") return answer(405);
        const { success } = await env.LIMIT.limit({ key: request.headers.get("cf-connecting-ip") ?? "none" });
        if (!success) return answer(429);
        const given = await read(request);
        if (!given) return answer(400);
        try {
            return await (path === "/v1/report" ? store(env, given) : remove(env, given));
        } catch {
            return answer(503);   // the database did not answer: the app tries again
        }
    },

    async scheduled(_event, env) {
        for (const table of ["reports", "days"]) {
            await env.DB.prepare(`DELETE FROM ${table} WHERE day < ?`).bind(today() - KEEP_DAYS).run();
        }
    },
};
