-- Version 1.1.0: the state, a table that refuses what is no report, and the number of reports a day.
CREATE TABLE reports_new (
    code TEXT PRIMARY KEY CHECK (length(code) = 32),
    day INTEGER NOT NULL CHECK (day > 20000),
    version TEXT NOT NULL CHECK (length(version) BETWEEN 1 AND 20),
    system TEXT NOT NULL CHECK (system IN ('Windows', 'macOS', 'Linux')),
    problem TEXT CHECK (length(problem) <= 300),
    settings TEXT CHECK (json_valid(settings)),
    state TEXT CHECK (json_valid(state)),
    speed TEXT CHECK (json_valid(speed)),
    computer TEXT CHECK (json_valid(computer))
) STRICT;
INSERT INTO reports_new (code, day, version, system, problem, settings, speed, computer)
    SELECT code, day, version, system, problem, settings, speed, computer FROM reports;
DROP TABLE reports;
ALTER TABLE reports_new RENAME TO reports;
CREATE INDEX reports_day ON reports (day);

-- Counts what arrived, so that a flood ends at the day's limit in worker.js.
CREATE TABLE days (day INTEGER PRIMARY KEY, reports INTEGER NOT NULL) STRICT;
INSERT INTO days SELECT day, count(*) FROM reports GROUP BY day;
CREATE TRIGGER reports_counted AFTER INSERT ON reports BEGIN
    INSERT INTO days VALUES (NEW.day, 1) ON CONFLICT (day) DO UPDATE SET reports = reports + 1;
END;
