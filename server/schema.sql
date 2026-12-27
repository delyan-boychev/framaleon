-- One row per report. The day, not the time, and nothing about the sender.
CREATE TABLE IF NOT EXISTS reports (
    code TEXT PRIMARY KEY,
    day INTEGER NOT NULL,      -- days since 1970
    version TEXT NOT NULL,
    system TEXT NOT NULL,
    problem TEXT,
    settings TEXT,             -- these four as JSON
    speed TEXT,
    computer TEXT,
    state TEXT
);
CREATE INDEX IF NOT EXISTS reports_day ON reports (day);
