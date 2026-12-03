#!/usr/bin/env python3
"""
GPU fault-injection campaign runner.

Changes vs. the original version (validated against real crash output via
scripts/test_crash.py before being ported here):

  1. No more `shell=True`. Env-var assignments in --command (e.g.
     "LD_LIBRARY_PATH=... VORTEX_DRIVER=rtlsim ...") are parsed out and passed
     via subprocess's env= instead. This is required for (2) to work at all --
     with shell=True, Python's reported returncode reflects the *shell's* exit
     code, not the real terminating signal of the child.

  2. When the binary crashes without ever managing to print its own JSON
     status (e.g. a Verilator RTL assertion -> abort() on the sim thread,
     where the custom SIGABRT handler itself deadlocks trying to clean up --
     see the "Resource deadlock avoided" case), we now fall back to the
     OS-reported terminating signal via subprocess's returncode. This is what
     actually lets Crash.signal get populated instead of staying NULL.

  3. output_crash_json() nests its diagnostic fields under an "error" or "crash" object.
     The parser now reads that object instead of silently ignoring it.

  4. A run that hits --timeout is a HANG (fault likely caused an infinite
     loop), not a crash. It's now recorded as outcome="timeout" instead of
     being lumped in with real crashes -- these are mechanistically different
     failure modes and mixing them would bias your crash statistics.

  5. A "crash" that happens with zero injection events logged is a setup/
     environment failure (wrong path, missing kernel.vxbin, bad
     LD_LIBRARY_PATH, etc.), not a hardware fault. The runner now aborts the
     whole campaign immediately with a clear message instead of quietly
     filling your database with hundreds of meaningless identical rows.
"""

import argparse
import datetime
import json
import os
import re
import shlex
import signal as signal_module
import sqlite3
import subprocess
import sys
from typing import Any, Dict, List, Tuple


# -------------------------------------------------
# Database Operations
# -------------------------------------------------

def connect_db(path: str) -> sqlite3.Connection:
    conn = sqlite3.connect(path)
    conn.execute("PRAGMA journal_mode=WAL;")
    conn.execute("PRAGMA synchronous=NORMAL;")
    conn.execute("PRAGMA foreign_keys=ON;")
    return conn


def init_db(conn: sqlite3.Connection, schema_path: str) -> None:
    with open(schema_path, "r", encoding="utf-8") as f:
        conn.executescript(f.read())


# -------------------------------------------------
# Campaign Management
# -------------------------------------------------

def get_campaign(conn: sqlite3.Connection, args: argparse.Namespace) -> int:
    cur = conn.cursor()
    cur.execute(
        """
        SELECT id FROM Campaign
        WHERE test_name=? AND cores=? AND warps=? AND threads=?
        """,
        (args.test_name, args.cores, args.warps, args.threads)
    )
    row = cur.fetchone()
    if row:
        return row[0]

    now = datetime.datetime.now()
    cur.execute(
        """
        INSERT INTO Campaign (test_name, cores, warps, threads, start_ts)
        VALUES (?, ?, ?, ?, ?)
        """,
        (args.test_name, args.cores, args.warps, args.threads, now)
    )
    conn.commit()
    return cur.lastrowid


# -------------------------------------------------
# Command execution (no shell=True -- see module docstring)
# -------------------------------------------------

def split_env_and_argv(command: str) -> Tuple[List[str], Dict[str, str]]:
    """Peel off leading VAR=value assignments (a shell feature we've lost by
    dropping shell=True) and turn them into an env dict instead. A relative
    executable path is left untouched -- it resolves against --cwd exactly
    like manually `cd`-ing there and running it would.
    """
    tokens = shlex.split(command)
    env = os.environ.copy()
    i = 0
    while i < len(tokens) and "=" in tokens[i] and not tokens[i].startswith("-"):
        key, _, value = tokens[i].partition("=")
        env[key] = value
        i += 1
    return tokens[i:], env


def run_command(command: str, cwd: str, timeout: int) -> Tuple[str, int]:
    """Runs one trial. Returns (raw_stdout, returncode).
    returncode is None if the run timed out (force-killed, no exit status).
    A negative returncode means the process was killed by that signal
    (-6 == SIGABRT, etc.) -- only reliable because we don't use shell=True.
    """
    argv, env = split_env_and_argv(command)
    try:
        proc = subprocess.run(
            argv, env=env, cwd=cwd,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True, errors="replace", timeout=timeout,
        )
        return proc.stdout or "", proc.returncode
    except FileNotFoundError:
        resolved = os.path.join(cwd, argv[0]) if cwd and not os.path.isabs(argv[0]) else argv[0]
        print(f"\nERROR: couldn't find/execute '{argv[0]}' (resolved near '{resolved}').", file=sys.stderr)
        print(f"Check --command and --cwd are correct and the binary is executable.", file=sys.stderr)
        sys.exit(4)
    except subprocess.TimeoutExpired as e:
        raw = e.stdout or ""
        if isinstance(raw, bytes):
            raw = raw.decode(errors="replace")
        return raw, None


# -------------------------------------------------
# Output Parser
# -------------------------------------------------

def strip_injection_lines(text: str) -> str:
    """Injection events are already stored structurally in the Injection table
    (queryable by bit_index/cycle) -- keeping them as raw text inside a crash
    message too is pure duplication. Strip those lines so Crash.message holds
    only the actual diagnostic content (config line, error/assertion, perf
    stats, etc.), not a second copy of data that belongs elsewhere.
    """
    inj_line = re.compile(r'^\s*\{"type"\s*:\s*"injection".*\}\s*$')
    return "\n".join(line for line in text.splitlines() if not inj_line.match(line))


def parse_output(output: str, returncode) -> Dict[str, Any]:
    result: Dict[str, Any] = {
        "status": None,
        "instructions": None,
        "cycles": None,
        "injections": [],
        "divergent_data": [],
        "message": None,
        "signal": None,
    }

    if not output:
        output = ""

    for line in output.splitlines():
        inj_match = re.search(
            r'"type"\s*:\s*"injection".*?"timestamp"\s*:\s*(0x[0-9a-fA-F]+|\d+).*?"bit_index"\s*:\s*(0x[0-9a-fA-F]+|\d+)',
            line
        )
        if inj_match:
            cycle_str, bit_str = inj_match.group(1), inj_match.group(2)
            result["injections"].append({
                "cycle": int(cycle_str, 16) if cycle_str.startswith(("0x", "0X")) else int(cycle_str),
                "bit_index": int(bit_str, 16) if bit_str.startswith(("0x", "0X")) else int(bit_str)
            })

        perf_match = re.search(r"PERF:\s*instrs=(-?\d+),\s*cycles=(-?\d+)", line)
        if perf_match:
            result["instructions"] = int(perf_match.group(1))
            result["cycles"] = int(perf_match.group(2))

    # Scan for any top-level JSON objects present anywhere in stdout
    decoder = json.JSONDecoder()
    pos = 0
    found_json = []
    while pos < len(output):
        idx = output.find('{', pos)
        if idx == -1:
            break
        try:
            obj, end = decoder.raw_decode(output, idx)
            found_json.append(obj)
            pos = end
        except json.JSONDecodeError:
            pos = idx + 1

    for obj in reversed(found_json):
        if isinstance(obj, dict) and "status" in obj:
            result.update(obj)
            break

    # Read diagnostic fields from "crash" or "error" nested objects
    if result["status"] == "crash":
        err = result.get("crash") or result.get("error")
        if isinstance(err, dict):
            result["signal"] = str(err.get("signal") or err.get("details") or "")
            if "message" in err:
                result["message"] = str(err.get("message", ""))
            else:
                result["message"] = (
                    f'{err.get("expression", "")}: {err.get("details", "")}'.strip(": ")
                )

    no_status_found = result["status"] is None
    if no_status_found:
        result["status"] = "crash"
        result["message"] = strip_injection_lines(output)

    # Distinguish a HANG (timeout, force-killed, no exit status) from a real crash
    if returncode is None and no_status_found:
        result["status"] = "timeout"
        result["message"] = (result["message"] or "") + \
            "\n\n[campaign runner: killed after timeout -- likely an infinite loop/hang from the injected fault]"

    # OS-level ground truth for terminating signals
    elif returncode is not None and returncode < 0 and not result["signal"]:
        result["signal"] = signal_module.Signals(-returncode).name
        if no_status_found:
            result["message"] = strip_injection_lines(output)

    return result


# -------------------------------------------------
# Database Inserts
# -------------------------------------------------

def insert_run(conn: sqlite3.Connection, cid: int, result: Dict[str, Any]) -> int:
    cur = conn.cursor()
    cur.execute(
        """
        INSERT INTO Run (cid, instructions, cycles, outcome, injection_count)
        VALUES (?, ?, ?, ?, ?)
        """,
        (
            cid,
            result.get("instructions"),
            result.get("cycles"),
            result["status"],
            len(result["injections"])
        )
    )
    return cur.lastrowid


def insert_injections(conn: sqlite3.Connection, run_id: int, injections: list) -> None:
    if not injections:
        return
    conn.executemany(
        "INSERT INTO Injection (run_id, bit_index, cycle) VALUES (?, ?, ?)",
        [(run_id, inj["bit_index"], inj["cycle"]) for inj in injections]
    )


def insert_sdc(conn: sqlite3.Connection, run_id: int, result: Dict[str, Any]) -> None:
    divergences = result.get("divergent_data", [])
    if not divergences:
        return
    conn.executemany(
        """
        INSERT INTO SDC (run_id, expected_v, actual_v, hamming_dist, index_value)
        VALUES (?, ?, ?, ?, ?)
        """,
        [
            (
                run_id,
                str(d.get("expected_v") or d.get("expected_value", "")),
                str(d.get("actual_v") or d.get("actual_value", "")),
                int(d["hamming_dist"] if "hamming_dist" in d else d.get("hamming_distance", 0)),
                int(d["index_value"] if "index_value" in d else d.get("index", 0))
            )
            for d in divergences
        ]
    )


SENTINEL_EXTRA = [  # recovery columns (ocl_sentinel -e N); added to older DBs on the fly
    ("status_before", "TEXT"), ("divergent_before", "INT"), ("lanes_before", "INT"),
    ("rec_tries", "INT"), ("rec_groups", "INT"), ("rec_elements", "INT"), ("rec_unresolved", "INT"),
    ("rec_policy", "INT"), ("poison_before", "INT"), ("full_relaunch", "INT"),  # ocl_sentinel -p
]


def ensure_sentinel_table(conn: sqlite3.Connection) -> None:
    conn.execute("CREATE TABLE IF NOT EXISTS Sentinel(run_id INTEGER PRIMARY KEY, alarm INT, "
                 "bad_value INT, missing INT, bad_tmask INT, slots INT)")
    have = {r[1] for r in conn.execute("PRAGMA table_info(Sentinel)")}
    for name, typ in SENTINEL_EXTRA:
        if name not in have:
            try:
                conn.execute(f"ALTER TABLE Sentinel ADD COLUMN {name} {typ}")
            except sqlite3.OperationalError:
                pass  # added meanwhile by a parallel runner


def insert_sentinel(conn: sqlite3.Connection, run_id: int, result: Dict[str, Any]) -> None:
    """ocl_sentinel only: outcome of the sentinel-lane checks (absent for other
    tests and for runs that crashed or timed out before printing their status).
    With recovery (-e N) also the outcome BEFORE recovery and what was relaunched;
    Run.outcome is then the outcome AFTER recovery."""
    if "sentinel_alarm" not in result:
        return
    s = result.get("sentinel") or {}
    r = result.get("recovery") or {}
    unresolved = r.get("unresolved")
    conn.execute(
        "INSERT INTO Sentinel (run_id, alarm, bad_value, missing, bad_tmask, slots, status_before, "
        "divergent_before, lanes_before, rec_tries, rec_groups, rec_elements, rec_unresolved, "
        "rec_policy, poison_before, full_relaunch) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        (run_id, int(bool(result["sentinel_alarm"])), s.get("bad_value"), s.get("missing"),
         s.get("bad_tmask"), s.get("slots"), r.get("status_before"), r.get("divergent_before"),
         r.get("lanes_before"), r.get("tries"), r.get("groups"), r.get("elements"),
         None if unresolved is None else int(bool(unresolved)),
         r.get("policy"), r.get("poison_before"),
         None if r.get("full_relaunch") is None else int(bool(r.get("full_relaunch"))))
    )


def insert_input_check(conn: sqlite3.Connection, run_id: int, result: Dict[str, Any]) -> None:
    """ocl_sentinel -c 1|2|3 only: input integrity check (A/B overwritten during
    the kernel). Own table, created on first use: databases of runs without
    -c are never modified, and `DROP TABLE InputCheck` undoes everything."""
    inp = result.get("input")
    if not isinstance(inp, dict) or not inp.get("check"):
        return
    conn.execute("CREATE TABLE IF NOT EXISTS InputCheck(run_id INTEGER PRIMARY KEY, "
                 "mode INT, alarm INT, bad_a INT, bad_b INT, bad_fix INT, elements INT, "
                 "unknown_location INT, reloads INT, bad_after INT)")
    b = lambda v: None if v is None else int(bool(v))
    conn.execute(
        "INSERT INTO InputCheck (run_id, mode, alarm, bad_a, bad_b, bad_fix, elements, "
        "unknown_location, reloads, bad_after) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
        (run_id, inp.get("check"), b(inp.get("alarm")), inp.get("bad_a"), inp.get("bad_b"),
         inp.get("bad_fix"), inp.get("elements"), b(inp.get("unknown_location")),
         inp.get("reloads"), inp.get("bad_after")))


def insert_heartbeat(conn: sqlite3.Connection, run_id: int, result: Dict[str, Any]) -> None:
    """ocl_bfs -s 4, 5 only: per-lane heartbeat (every lane writes ERR[tid] = 0 at
    the end of the kernel). Own table, created on first use (databases of runs
    without it are never modified)."""
    h = result.get("heartbeat")
    if not isinstance(h, dict):
        return
    conn.execute("CREATE TABLE IF NOT EXISTS Heartbeat(run_id INTEGER PRIMARY KEY, "
                 "slots INT, unwritten INT, other INT, flagged INT)")
    cols = [r[1] for r in conn.execute("PRAGMA table_info(Heartbeat)")]
    if "flagged" not in cols:                       # table created before -s 5
        conn.execute("ALTER TABLE Heartbeat ADD COLUMN flagged INT")
    conn.execute("INSERT INTO Heartbeat (run_id, slots, unwritten, other, flagged) VALUES (?, ?, ?, ?, ?)",
                 (run_id, h.get("slots"), h.get("unwritten"), h.get("other"), h.get("flagged")))


def insert_divergence(conn: sqlite3.Connection, run_id: int, result: Dict[str, Any]) -> None:
    """ocl_sentinel -D 1|2|3 only: divergent kernel. Own table, created on first
    use (databases of runs without -D are never modified)."""
    d = result.get("divergence")
    if not isinstance(d, dict) or not d.get("mode"):
        return
    conn.execute("CREATE TABLE IF NOT EXISTS Divergence(run_id INTEGER PRIMARY KEY, "
                 "mode INT, per_path INT, bad_branch INT, branch_real_bad INT, div_path_b INT)")
    conn.execute(
        "INSERT INTO Divergence (run_id, mode, per_path, bad_branch, branch_real_bad, div_path_b) "
        "VALUES (?, ?, ?, ?, ?, ?)",
        (run_id, d.get("mode"), d.get("per_path"), d.get("bad_branch"),
         d.get("branch_real_bad"), d.get("div_path_b")))


def insert_crash(conn: sqlite3.Connection, run_id: int, result: Dict[str, Any], save_log: bool) -> None:
    message = result.get("message")
    conn.execute(
        "INSERT INTO Crash (run_id, signal, message, message_size) VALUES (?, ?, ?, ?)",
        (
            run_id,
            result.get("signal"),
            message if save_log else None,
            len(message) if message else 0
        )
    )


# -------------------------------------------------
# Main Routine
# -------------------------------------------------

def main():
    parser = argparse.ArgumentParser(description="GPU fault injection experiment runner")

    parser.add_argument("--db", required=True, help="SQLite database path")
    parser.add_argument("--schema", required=True, help="SQL schema path")

    parser.add_argument("--test-name", required=True, help="Kernel/test name")
    parser.add_argument("--cores", type=int, required=True)
    parser.add_argument("--warps", type=int, required=True)
    parser.add_argument("--threads", type=int, required=True)

    parser.add_argument("--command", required=True,
                         help="Command to execute, e.g. "
                              "'LD_LIBRARY_PATH=/abs/path/runtime VORTEX_DRIVER=rtlsim ./vecadd -n64'")
    parser.add_argument("--cwd", default=None,
                         help="Working directory to run --command from (relative paths in --command, "
                              "including LD_LIBRARY_PATH, resolve against this)")
    parser.add_argument("--timeout", type=int, default=None, help="Maximum execution time in seconds")

    parser.add_argument("--save-masked-injections", action="store_true", help="Store injections for masked errors")
    parser.add_argument("--save-crash-log", action="store_true", help="Store complete crash logs")

    args = parser.parse_args()

    conn = connect_db(args.db)
    init_db(conn, args.schema)
    # sentinel results (ocl_sentinel); created here so existing DBs and
    # schema.sql need no change
    ensure_sentinel_table(conn)
    cid = get_campaign(conn, args)

    #print(f"Running: {args.command}  (cwd={args.cwd})")

    raw, returncode = run_command(args.command, args.cwd, args.timeout)
    result = parse_output(raw, returncode)

    if result["status"] == "crash" and not result["injections"] and "injection" not in raw:
        print("\nERROR: process failed before any fault was injected -- this is a setup/config "
              "problem (bad path, missing kernel file, wrong LD_LIBRARY_PATH, etc.), not a real "
              "fault-injection crash. Fix --command/--cwd before running a campaign.", file=sys.stderr)
        print(f"  raw output: {raw!r}", file=sys.stderr)
        conn.close()
        sys.exit(3)

    run_id = insert_run(conn, cid, result)

    if result["status"] != "masked_error" or args.save_masked_injections:
        insert_injections(conn, run_id, result["injections"])

    if result["status"] == "sdc":
        insert_sdc(conn, run_id, result)
    elif result["status"] in ("crash", "timeout"):
        insert_crash(conn, run_id, result, args.save_crash_log)
    insert_sentinel(conn, run_id, result)
    insert_input_check(conn, run_id, result)
    insert_divergence(conn, run_id, result)
    insert_heartbeat(conn, run_id, result)

    conn.commit()
    conn.close()

    print(f"Stored run {run_id}: {result['status']}"
          + (f" (signal={result['signal']})" if result.get("signal") else ""))


if __name__ == "__main__":
    main()




