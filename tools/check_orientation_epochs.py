"""
Synthetic check for the mount-orientation macros.

Builds made-up cars in an in-memory DuckDB, runs the text of
motherduck_macros.sql over them on the real gps_logs DDL, and asserts on the
result. Nothing here connects to MotherDuck or D1.

Usage, from the repo root:

    uv run --no-project --with duckdb==2.0.1 python tools/check_orientation_epochs.py [macros.sql] [--record]

The DuckDB version is pinned to the one MotherDuck runs.

--record prints the rows test_noop compares against, then exits without testing.
"""

import argparse
import datetime
import functools
import sys
from pathlib import Path

import duckdb

SQL_DIR = Path(__file__).resolve().parent.parent / "src" / "worker" / "motherduck"
SCHEMA_PATH = SQL_DIR / "motherduck_schema.sql"
macros_path = SQL_DIR / "motherduck_macros.sql"  # replaced by the command-line argument

# Everything from this statement on is not needed for orientation correction.
MACROS_END = "CREATE OR REPLACE MACRO trip_metrics()"

# (day of May 2026, roll, pitch, yaw, stationary rows, turning rows[, has_gyro=True])
F, T = 600, 3000
DEVICES = {
    "solid": [(1, 3, 1, 5, F, T), (2, 3.5, 1.5, 6, 50, T), (3, 2.5, 0.5, 4, F, T), (4, 3.2, 1.2, 5, F, 100),
              (5, 3, 1, 5, 30, 0), (6, 3, 1, 5, 0, T), (7, 3, 1, 5, F, T, False)],
    "one-change": [(1, 0, 0, 0, F, T), (2, 0, 0, 0, 50, 0), (3, 10, 0, 30, F, T), (4, 0, 0, 0, 50, 0), (5, 10, 0, 30, F, 100)],
    "gap": [(1, 0, 0, 0, F, T), (2, 0, 0, 0, 50, 0), (3, 10, 0, 30, F, 100), (4, 10, 0, 30, 50, T),
            (5, 10, 0, 30, 0, T), (6, 10, 0, 30, F, T)],
    "every-day": [(1, 0, 0, 0, F, T), (2, 10, 0, 30, F, T), (3, -10, 0, -30, F, T)],
    "there-and-back": [(1, 0, 0, 0, F, T), (2, 10, 0, 30, F, T), (3, -1.5, 0, -3, F, T), (4, 50, 0, 0, 50, 0)],
    "inverted": [(1, 179.5, 0, 5, F, T), (2, -179.5, 0, 175, F, T), (3, 179.5, 0, -179, F, T)],
    "no-anchor": [(1, 5, 0, 5, F, 0), (2, 7, 0, 5, 50, 0)],
    "roll-only": [(1, 0, 0, 0, F, T), (2, 10, 0, 0, F, T)],
    "pitch-only": [(1, 0, 0, 0, F, T), (2, 0, 10, 0, F, T), (3, 0, 0, 0, 50, 0)],
    "yaw-only": [(1, 0, 0, 0, F, T), (2, 0, 0, 30, F, T)],
    "small-tilt": [(1, 0, 0, 0, F, T), (2, 4, 3, 0, F, T)],   # 5.0 deg total: under the limit
    "small-both": [(1, 0, 0, 0, F, T), (2, 3, 0, 10, F, T)],  # the only fixture that needs the roll-and-yaw rule
    # Pins the circular yaw difference: 179 to -179 is 2 deg, not 358.
    "yaw-wrap": [(1, 0, 0, 179, F, T), (2, 3, 0, -179, F, T)],
    # Pins tilt_step_threshold_deg from below: 5.8 deg is not a change.
    "tilt-under": [(1, 0, 0, 0, F, T), (2, 5.8, 0, 0, F, T)],
    # Pins tilt_step_threshold_deg from above: 7 deg is a change.
    "tilt-over": [(1, 0, 0, 0, F, T), (2, 7, 0, 0, F, T)],
    # Pins yaw_step_threshold_deg from above: 5 deg with a roll jump is a change.
    "yaw-over": [(1, 0, 0, 0, F, T), (2, 3, 0, 5, F, T)],
}

# Runs the pipeline's levelling backwards, with a 0.97 accelerometer scale and a
# fixed gyro bias. The varying longitudinal term is required: without it the yaw
# regression is singular.
GENERATE_GPS_LOGS = """
INSERT INTO gps_logs BY NAME
WITH s AS (
  SELECT *, 0.0 AS mph, 0.0 AS wz, 0.0 AS lng, i AS k FROM spec, LATERAL (SELECT UNNEST(range(nstop)) i)
  UNION ALL
  SELECT *, 20 + (i%15)*1.5, (CASE WHEN i%2=0 THEN 1 ELSE -1 END)*(5.5 + (i%11)*2.0), 0.15*((i%7)-3.0), nstop+i
  FROM spec, LATERAL (SELECT UNNEST(range(nturn)) i)
),
v AS (SELECT *, mph*0.44704*RADIANS(wz)/9.80665 AS lat, RADIANS(roll) r, RADIANS(pitch) p, RADIANS(yaw) y FROM s),
l AS (SELECT *, COS(y)*lng - SIN(y)*lat AS lx, SIN(y)*lng + COS(y)*lat AS ly FROM v)
SELECT (ROW_NUMBER() OVER ())::INT AS id, device_id, k AS seq,
  day::TIMESTAMP + INTERVAL 10 HOUR + to_milliseconds(k*100) AS timestamp,
  mph AS speed, TRUE AS gps_valid, 0.0 AS rms_vibration,
  0.97*(COS(p)*lx - SIN(p))                                   AS avg_x,
  0.97*(SIN(p)*SIN(r)*lx + COS(r)*ly + COS(p)*SIN(r))         AS avg_y,
  0.97*(SIN(p)*COS(r)*lx - SIN(r)*ly + COS(p)*COS(r))         AS avg_z,
  CASE WHEN gyro THEN 0.3 - SIN(p)*wz END                     AS gyro_x,
  CASE WHEN gyro THEN -0.2 + COS(p)*SIN(r)*wz END             AS gyro_y,
  CASE WHEN gyro THEN 0.1 + COS(p)*COS(r)*wz END              AS gyro_z
FROM l
"""

# orientation_calibration()'s columns before orientation epochs, in order.
EXISTING_COLUMNS = (
    "device_id", "day", "roll_rad", "pitch_rad", "gravity_scale", "roll_deg", "pitch_deg",
    "stop_rows", "tilt_source", "gyro_bias_x", "gyro_bias_y", "gyro_bias_z", "gyro_bias_source",
    "turn_rows", "regression_gain", "regression_r2", "turn_balance",
    "yaw_rad_applied", "yaw_deg_applied", "yaw_deg_raw",
    "correction_status", "correction_source", "roll_step_deg", "yaw_step_deg",
)

# The "solid" car as computed by the macros committed at 864892f (--record).
SOLID_EXPECTED = [
    ('solid', datetime.date(2026, 5, 1), 0.05235987606728171, 0.01745329226608511, 0.9700000450291574, 2.9999999144832885, 0.9999999854549975, 600, 'device_day', 0.30000001192092896, -0.20000000298023224, 0.10000000149011612, 'device_day', 3000, 1.000000033783386, 1.000000000000002, 1.0, 0.08726646287154549, 5.000000015574655, 5.000000015574655, 'ok', 'device_day_regression', 0.0, 4.749994975128402e-08),
    ('solid', datetime.date(2026, 5, 2), 0.05235987606728171, 0.01745329226608511, 0.9700000450291574, 2.9999999144832885, 0.9999999854549975, 50, 'device_pooled', 0.30000001192092896, -0.20000000298023224, 0.10000000149011612, 'device_pooled', 3000, 0.9999698650279408, 0.9999999999999997, 1.0, 0.10494736702489146, 6.013041201536708, 6.013041201536708, 'ok', 'device_day_regression', 0.0, 1.013041233462002),
    ('solid', datetime.date(2026, 5, 3), 0.04363323224102609, 0.008726646882952206, 0.9699999528570262, 2.500000053924946, 0.5000000356941567, 600, 'device_day', 0.30000001192092896, -0.20000000298023224, 0.10000000149011612, 'device_day', 3000, 0.9999999351859972, 1.0000000000000004, 1.0, 0.06981316993543073, 3.9999999917297866, 3.9999999917297866, 'ok', 'device_day_regression', 0.49999986055834267, 0.999999976344919),
    ('solid', datetime.date(2026, 5, 4), 0.05585053541561689, 0.02094395155939038, 0.9700000143051146, 3.199999962860781, 1.200000030679508, 600, 'device_day', 0.30000001192092896, -0.20000000298023224, 0.10000000149011612, 'device_day', 100, 0.9999999838048593, 0.9999999999999982, 1.0, 0.08726646287154549, 5.000000015574655, 4.999999920574757, 'fallback_device_pooled', 'device_pooled_median', 0.2000000483774924, 4.74999488631056e-08),
    ('solid', datetime.date(2026, 5, 5), 0.05235987606728171, 0.01745329226608511, 0.9700000450291574, 2.9999999144832885, 0.9999999854549975, 30, 'device_pooled', 0.30000001192092896, -0.20000000298023224, 0.10000000149011612, 'device_pooled', None, None, None, None, 0.08726646287154549, 5.000000015574655, None, 'fallback_device_pooled', 'device_pooled_median', 0.0, None),
    ('solid', datetime.date(2026, 5, 6), 0.0, 0.0, 1.0, None, None, None, 'none', 0.0, 0.0, 0.0, 'none', None, None, None, None, 0.08726646287154549, 5.000000015574655, None, 'uncorrected', 'identity_no_stationary_data', None, None),
    ('solid', datetime.date(2026, 5, 7), 0.05235987606728171, 0.01745329226608511, 0.9700000450291574, 2.9999999144832885, 0.9999999854549975, 600, 'device_day', 0.30000001192092896, -0.20000000298023224, 0.10000000149011612, 'device_pooled', None, None, None, None, 0.08726646287154549, 5.000000015574655, None, 'fallback_device_pooled', 'device_pooled_median', 0.0, None),
]


# What orientation_epochs() should say about each car in DEVICES.
EPOCHS = {  # device: (orientation_epoch per day, days with mount_change_detected)
    "solid": ([1] * 7, []),
    "one-change": ([1, None, 2, 2, 2], [3]),
    "gap": ([1, None, None, None, None, 2], [6]),
    "every-day": ([1, 2, 3], [2, 3]),
    "there-and-back": ([1, 2, 3, 3], [2, 3]),
    "inverted": ([1, 1, 1], []),
    "no-anchor": ([1, 1], []),
    "roll-only": ([1, 2], [2]),
    "pitch-only": ([1, 2, 2], [2]),
    "yaw-only": ([1, 1], []),
    "small-tilt": ([1, 1], []),
    "small-both": ([1, 2], [2]),
    "yaw-wrap": ([1, 1], []),
    "tilt-under": ([1, 1], []),
    "tilt-over": ([1, 2], [2]),
    "yaw-over": ([1, 2], [2]),
}


def build(devices):
    """A fresh database holding `devices`, with both corrected tables rebuilt."""
    con = duckdb.connect()
    con.execute(SCHEMA_PATH.read_text(encoding="utf-8-sig"))

    macros = macros_path.read_text(encoding="utf-8-sig")
    con.execute(macros[:macros.index(MACROS_END)])

    con.execute("CREATE TABLE spec(device_id VARCHAR, day DATE, roll DOUBLE, pitch DOUBLE,"
                " yaw DOUBLE, nstop INT, nturn INT, gyro BOOLEAN)")
    rows = []
    for device_id, days in devices.items():
        for day, roll, pitch, yaw, nstop, nturn, *gyro in days:
            rows.append((device_id, datetime.date(2026, 5, day), roll, pitch, yaw, nstop, nturn,
                         gyro[0] if gyro else True))
    con.executemany("INSERT INTO spec VALUES (?, ?, ?, ?, ?, ?, ?, ?)", rows)
    con.execute(GENERATE_GPS_LOGS)

    for table in ("orientation_calibration", "gps_logs_corrected"):
        con.execute(f"CREATE OR REPLACE TABLE {table} AS SELECT * FROM {table}()")
    return con


@functools.cache
def fleet():
    """Every car in DEVICES, built once and shared. Tests must only read it."""
    return build(DEVICES)


def solid_rows():
    return fleet().execute(
        f"SELECT {', '.join(EXISTING_COLUMNS)} FROM orientation_calibration"
        " WHERE device_id = 'solid' ORDER BY day").fetchall()


def test_noop():
    actual = solid_rows()
    assert len(actual) == len(SOLID_EXPECTED), f"{len(actual)} rows, expected {len(SOLID_EXPECTED)}"

    worst = 0.0
    differences = []
    for got_row, want_row in zip(actual, SOLID_EXPECTED):
        for column, got, want in zip(EXISTING_COLUMNS, got_row, want_row):
            if isinstance(want, float) and isinstance(got, float):
                delta = abs(got - want)
                worst = max(worst, delta)
                same = delta <= 1e-9
            else:
                same = got == want
            if not same:
                differences.append(f"{want_row[1]} {column}: got {got!r}, expected {want!r}")
    assert not differences, "; ".join(differences)
    return f"{len(actual)} rows, largest float difference {worst:.1e}"


def test_rows_preserved():
    con = fleet()
    per_day = ("SELECT device_id, timestamp::DATE AS day, COUNT(*) FROM {}"
               " GROUP BY ALL ORDER BY ALL")
    source = con.execute(per_day.format("gps_logs")).fetchall()
    corrected = con.execute(per_day.format("gps_logs_corrected")).fetchall()
    differing = sorted(set(source) ^ set(corrected))
    assert not differing, f"per device-day counts differ, first of {len(differing)}: {differing[:4]}"

    total = sum(count for _, _, count in corrected)
    assert total == 137_530, f"{total} rows, expected 137530"

    orphans = con.execute("SELECT COUNT(*) FROM gps_logs_corrected"
                          " WHERE correction_status IS NULL"
                          " OR correction_status = 'no_calibration_row'").fetchone()[0]
    assert orphans == 0, f"{orphans} rows have no status or no calibration row"
    return f"{total} rows over {len(corrected)} device-days"


def test_epochs():
    rows = fleet().execute(
        "SELECT device_id, day, orientation_epoch, mount_change_detected"
        " FROM orientation_epochs() ORDER BY device_id, day").fetchall()
    differences = []
    for device_id, (epochs, change_days) in EPOCHS.items():
        got = [row for row in rows if row[0] == device_id]
        got_epochs = [epoch for _, _, epoch, _ in got]
        # "is not False" so a NULL flag shows up as a wrong day.
        got_changes = [day.day for _, day, _, changed in got if changed is not False]
        if (got_epochs, got_changes) != (epochs, change_days):
            differences.append(f"{device_id}: got {got_epochs} changes {got_changes},"
                               f" expected {epochs} changes {change_days}")
    assert not differences, "; ".join(differences)
    days = sum(len(epochs) for epochs, _ in EPOCHS.values())
    assert len(rows) == days, f"{len(rows)} rows, expected {days}"
    return f"{len(rows)} device-days over {len(EPOCHS)} cars"


def rows_by_day(con, *columns):
    """orientation_calibration as {(device_id, day of May): {column: value}}."""
    cursor = con.execute(f"SELECT device_id, day, {', '.join(columns)} FROM orientation_calibration")
    return {(device_id, day.day): dict(zip(columns, values))
            for device_id, day, *values in cursor.fetchall()}


def near(got, want):
    """Equality, with angles and scales allowed 0.01."""
    if isinstance(want, (int, float)) and not isinstance(want, bool):
        return got is not None and abs(got - want) <= 0.01
    return got == want


def check_cells(con, expected):
    """Assert {(device_id, day): {column: value}} against orientation_calibration."""
    columns = sorted({column for cells in expected.values() for column in cells})
    actual = rows_by_day(con, *columns)
    differences = []
    for (device_id, day), cells in expected.items():
        for column, want in cells.items():
            got = actual[device_id, day][column]
            if not near(got, want):
                differences.append(f"{device_id} {day} {column}: got {got!r}, expected {want!r}")
    assert not differences, "; ".join(differences)


OUTCOME = ("roll_deg", "yaw_deg_applied", "tilt_source", "correction_status", "correction_source")
AMBIGUOUS = (None, 0, "none", "uncorrected", "identity_mount_change_ambiguous")


def outcomes(rows):
    return {key: dict(zip(OUTCOME, values)) for key, values in rows.items()}


def test_one_change():
    check_cells(fleet(), outcomes({
        ("one-change", 2): AMBIGUOUS,
        ("one-change", 4): (10, 30, "device_pooled", "fallback_device_pooled", "device_pooled_median"),
        ("one-change", 5): (10, 30, "device_day", "fallback_device_pooled", "device_pooled_median"),
    }))
    return "days after the change borrow only from their own epoch"


def test_gap():
    expected = outcomes({
        ("gap", 2): AMBIGUOUS,
        ("gap", 3): (10, 0, "device_day", "yaw_unavailable", "level_only_no_yaw"),
        ("gap", 4): AMBIGUOUS,
        ("gap", 5): (None, 0, "none", "uncorrected", "identity_no_stationary_data"),
    })
    expected["gap", 2].update(stop_rows=50, gravity_scale=1.0)
    for day in (2, 3, 4, 5):
        expected["gap", day].update(roll_step_deg=None, yaw_step_deg=None)
    check_cells(fleet(), expected)
    return "nothing is pooled into the gap"


def test_every_day():
    expected = outcomes({
        ("every-day", day): (angle, 3 * angle, "device_day", "ok", "device_day_regression")
        for day, angle in ((1, 0), (2, 10), (3, -10))
    })
    for cells in expected.values():
        cells.update(roll_step_deg=0, yaw_step_deg=0)
    check_cells(fleet(), expected)
    return "each day is its own epoch"


def test_there_and_back():
    check_cells(fleet(), outcomes({
        ("there-and-back", 4): (-1.5, -3, "device_pooled", "fallback_device_pooled", "device_pooled_median"),
    }))
    return "a returned mount is not rejoined to its first epoch"


def test_inverted():
    check_cells(fleet(), outcomes({
        ("inverted", day): (roll, yaw, "device_day", "ok", "device_day_regression")
        for day, roll, yaw in ((1, 179.5, 5), (2, -179.5, 175), (3, 179.5, -179))
    }))
    return "angles either side of 180 deg keep their own values"


def test_no_anchor():
    check_cells(fleet(), outcomes({
        ("no-anchor", 2): (5, 0, "device_pooled", "yaw_unavailable", "level_only_no_yaw"),
    }))
    return "a car with no anchor still pools its tilt"


def test_pitch_only():
    check_cells(fleet(), {("pitch-only", 3): {
        "pitch_deg": 10, "roll_deg": 0, "yaw_deg_applied": 0,
        "tilt_source": "device_pooled", "orientation_epoch": 2}})
    return "a pitch-only move bounds the tilt pool"


def test_no_powered_day_anywhere():
    # The list of tilts that anchors are solved with is NULL here.
    con = build({"sparse": [(1, 5, 0, 5, 50, 0), (2, 5, 0, 5, 60, T)]})
    common = {"orientation_epoch": 1, "tilt_source": "device_pooled", "roll_deg": 5, "yaw_deg_applied": 5}
    check_cells(con, {
        ("sparse", 1): {**common, "correction_status": "fallback_device_pooled"},
        ("sparse", 2): {**common, "correction_status": "ok"},
    })
    count = con.execute("SELECT COUNT(*) FROM orientation_calibration").fetchone()[0]
    assert count == 2, f"{count} rows, expected 2"
    return "builds and pools as one epoch"


def test_diagnostics():
    query = ("SELECT device_id, day, orientation_epoch, mount_change_detected"
             " FROM {} ORDER BY device_id, day")
    table = fleet().execute(query.format("orientation_calibration")).fetchall()
    diagnostics = fleet().execute(query.format("orientation_diagnostics()")).fetchall()
    assert diagnostics == table, f"{len(diagnostics)} rows differ from the table's {len(table)}"
    return f"{len(diagnostics)} rows match the table"


def test_columns():
    added = ["orientation_epoch", "mount_change_detected"]

    def columns(table):
        return [column[0] for column in fleet().execute(f"SELECT * FROM {table} LIMIT 0").description]

    got = columns("orientation_calibration")
    assert got == list(EXISTING_COLUMNS) + added, f"calibration columns: {got}"
    leaked = set(added) & set(columns("gps_logs_corrected"))
    assert not leaked, f"gps_logs_corrected gained {sorted(leaked)}"
    return f"{len(got)} columns"


def main():
    global macros_path
    parser = argparse.ArgumentParser(description="Synthetic check for the orientation macros.")
    parser.add_argument("macros", nargs="?", type=Path, default=macros_path,
                        help="macros file to test (default: the repo's)")
    parser.add_argument("--record", action="store_true",
                        help="print the rows for SOLID_EXPECTED instead of testing")
    args = parser.parse_args()
    macros_path = args.macros

    if args.record:
        print("SOLID_EXPECTED = [")
        for row in solid_rows():
            print(f"    {row!r},")
        print("]")
        return 0

    failed = False
    tests = [(name, fn) for name, fn in globals().items() if name.startswith("test_")]
    for name, test in tests:
        try:
            print(f"PASS {name}: {test()}")
        except Exception as error:
            failed = True
            print(f"FAIL {name}: {type(error).__name__}: {error}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
