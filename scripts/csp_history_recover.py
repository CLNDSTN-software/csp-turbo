r"""Offline CLI inspector & .clip recovery tool for CSP-Turbo Running File History.

Reads <history_dir>\history.db (SQLite WAL) and can list tracked documents,
list timestamped commits/checkpoints, or inspect store disk usage even while CSP is closed.
"""
from __future__ import annotations

import argparse
import sqlite3
from datetime import datetime, timezone
from pathlib import Path


def fmt_local(epoch: int) -> str:
    if not epoch:
        return "(none)"
    return datetime.fromtimestamp(epoch, tz=timezone.utc).astimezone().strftime("%Y-%m-%d %I:%M:%S %p %Z")


def main() -> None:
    default_dir = str(Path(__file__).resolve().parent.parent / "history")
    ap = argparse.ArgumentParser(description="Inspect CSP-Turbo Running File History store")
    ap.add_argument("--dir", default=default_dir, help="History store directory")
    ap.add_argument("--doc", default="", help="Filter by doc_id or filename substring")
    args = ap.parse_args()

    root = Path(args.dir)
    db_path = root / "history.db"
    if not db_path.exists():
        print(f"No history database yet at {db_path}")
        return

    con = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True)
    cur = con.cursor()

    docs = cur.execute(
        """
        SELECT d.doc_id, d.display_name, d.file_path,
               (SELECT COUNT(*) FROM checkpoints p WHERE p.doc_id = d.doc_id),
               (SELECT COUNT(*) FROM commits c WHERE c.doc_id = d.doc_id),
               COALESCE((SELECT SUM(file_size) FROM checkpoints p WHERE p.doc_id = d.doc_id), 0)
        FROM documents d
        ORDER BY d.last_open_utc DESC
        """
    ).fetchall()

    print(f"History DB: {db_path} ({db_path.stat().st_size / (1024*1024):.2f} MB)")
    print(f"Tracked documents: {len(docs)}\n")
    for doc_id, name, fpath, n_cp, n_cm, cp_bytes in docs:
        if args.doc and args.doc.lower() not in name.lower() and args.doc.lower() != doc_id.lower():
            continue
        print(f"[{doc_id}] {name}  ({n_cp} base .clip, {n_cm} WAL commits, {cp_bytes / (1024*1024):.1f} MB checkpoints)")
        print(f"    Path: {fpath}")
        rows = cur.execute(
            """
            SELECT 'commit', commit_id, checkpoint_id, created_epoch, op_kind, dirty_tiles
            FROM commits WHERE doc_id = ?
            UNION ALL
            SELECT 'checkpoint', 0, checkpoint_id, created_epoch, 10, file_size
            FROM checkpoints WHERE doc_id = ?
            ORDER BY 4 DESC LIMIT 12
            """,
            (doc_id, doc_id),
        ).fetchall()
        for kind, cid, cpid, ep, op, val in rows:
            if kind == "checkpoint":
                print(f"    - {fmt_local(ep)} | BASE CP #{cpid} ({val / (1024*1024):.1f} MB)")
            else:
                op_name = {2: "Stroke", 3: "Redo", 4: "Undo", 5: "Group"}.get(op, f"Op{op}")
                print(f"    - {fmt_local(ep)} | Commit #{cid} (base #{cpid}) {op_name}, {val} tiles")
        print()

    con.close()


if __name__ == "__main__":
    main()
