#pragma once

// ============================================================================
// A drawing's history keeps its own name, its own file and its own contents,
// also when several drawings are open and the user switches between them.
//
// Everything here runs headless in %TEMP%\csp_turbo_identity_tests_<pid>\.
// Every engine and store gets a folder in there, never the live history.
// ============================================================================

#include "../src/running_file_history.hpp"
#include "../src/history_journal.hpp"
#include "../src/clip_splicer.hpp"
#include "crash_hardening_tests.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace history_identity_tests {

using namespace csp_turbo;

inline constexpr uint32_t kTile    = 64u;
inline constexpr uint32_t kTileLen = kTile * kTile * 5u;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
inline bool sql_exec(const std::wstring& db_path, const std::string& sql) {
    const auto& sq = WinSqlite3Api::get();
    void* db = nullptr;
    if (sq.open_v2(wide_to_utf8(db_path).c_str(), &db, WinSqlite3Api::kOpenRW, nullptr) != WinSqlite3Api::kOk || !db) return false;
    if (sq.busy_timeout) sq.busy_timeout(db, 3000);
    const bool ok = (sq.exec(db, sql.c_str(), nullptr, nullptr, nullptr) == WinSqlite3Api::kOk);
    sq.close_v2(db);
    return ok;
}

// First column of the first row, as text. Empty when there is no row.
inline std::string sql_text(const std::wstring& db_path, const std::string& sql) {
    const auto& sq = WinSqlite3Api::get();
    void* db = nullptr;
    std::string out;
    if (sq.open_v2(wide_to_utf8(db_path).c_str(), &db, WinSqlite3Api::kOpenRW, nullptr) != WinSqlite3Api::kOk || !db) return out;
    if (sq.busy_timeout) sq.busy_timeout(db, 3000);
    void* st = nullptr;
    if (sq.prepare_v2(db, sql.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
        if (sq.step(st) == WinSqlite3Api::kRow) {
            if (const auto* p = sq.column_text(st, 0)) out = reinterpret_cast<const char*>(p);
        }
        sq.finalize(st);
    }
    sq.close_v2(db);
    return out;
}

inline int64_t sql_int(const std::wstring& db_path, const std::string& sql) {
    const std::string t = sql_text(db_path, sql);
    return t.empty() ? 0 : std::strtoll(t.c_str(), nullptr, 10);
}

inline std::string sql_quoted(const std::wstring& w) {
    std::string out = "'";
    for (char c : wide_to_utf8(w)) {
        out.push_back(c);
        if (c == '\'') out.push_back('\'');
    }
    return out + "'";
}

// Runs SQL on the small database inside a .clip file, which sits behind the pixel data at the end of the file.
inline bool edit_clip_database(const std::wstring& clip, const std::string& sql) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(clip, raw) || raw.size() < 96u) return false;
    const uint64_t off = clip_be::read64(raw.data() + 0x30);
    const uint64_t len = clip_be::read64(raw.data() + off + 8u);
    const std::wstring tmp = clip + L".edit.sqlite";
    if (!write_file_bytes(tmp, raw.data() + off + 16u, static_cast<size_t>(len))) return false;
    if (!sql_exec(tmp, sql)) return false;
    std::vector<uint8_t> db;
    const bool read_ok = read_file_bytes(tmp, db);
    DeleteFileW(tmp.c_str());
    if (!read_ok) return false;
    raw.resize(static_cast<size_t>(off));
    const char tag[8] = { 'C','H','N','K','S','Q','L','i' };
    raw.insert(raw.end(), tag, tag + 8);
    clip_be::append64(raw, static_cast<uint64_t>(db.size()));
    raw.insert(raw.end(), db.begin(), db.end());
    const char foot[8] = { 'C','H','N','K','F','o','o','t' };
    raw.insert(raw.end(), foot, foot + 8);
    clip_be::append64(raw, 0u);
    clip_be::write64(raw.data() + 0x08, static_cast<uint64_t>(raw.size()));
    return write_file_bytes(clip, raw.data(), raw.size());
}

inline bool add_recovery_info(const std::wstring& clip, const std::wstring& file_path, const std::wstring& canvas_name) {
    return edit_clip_database(clip,
        "CREATE TABLE RecoveryInfo(_PW_ID INTEGER PRIMARY KEY, FilePath TEXT, CanvasName TEXT);"
        "INSERT INTO RecoveryInfo VALUES(1, " + sql_quoted(file_path) + ", " + sql_quoted(canvas_name) + ");");
}

// Makes the file bigger, so that it does not count as a copy of an existing checkpoint.
inline bool pad_clip(const std::wstring& clip, int bytes) {
    return edit_clip_database(clip,
        "CREATE TABLE IF NOT EXISTS Padding(Data BLOB); INSERT INTO Padding VALUES(zeroblob(" + std::to_string(bytes) + "));");
}

// CSP's string object, as the open hook reads it.
struct PwString {
    alignas(16) uint8_t raw[64]{};
    std::wstring        text;
    explicit PwString(const std::wstring& s) : text(s) {
        *reinterpret_cast<const wchar_t**>(raw + 0x08) = text.c_str();
        *reinterpret_cast<int32_t*>(raw + 0x18)        = static_cast<int32_t>(text.size());
    }
};

// A drawing on disk plus the layer tree CSP would hold in memory for it: one layer with one tile.
struct Drawing {
    std::wstring path;
    std::string  id;
    std::string  uuid;
    std::string  ext;
    std::vector<uint8_t> pixels = std::vector<uint8_t>(kTileLen, 0u);

    alignas(16) uint8_t te[0x48]{};
    alignas(16) uint8_t off[0x120]{};
    alignas(16) uint8_t lvl[0x80]{};
    alignas(16) uint8_t mip[0x80]{};
    alignas(16) uint8_t layer[0x260]{};
    alignas(16) uint8_t root[0x260]{};
    BoostSharedPtr mip_sp{};
    BoostSharedPtr child_sp{};

    Drawing(const std::wstring& p, uint8_t tag) : path(p), id(history_util::doc_id_from_path(p)) {
        static constexpr char kHex[] = "0123456789ABCDEF";
        uint8_t u[16];
        for (int i = 0; i < 16; ++i) u[i] = static_cast<uint8_t>(tag + i * 3);
        for (uint8_t b : u) { uuid.push_back(kHex[b >> 4]); uuid.push_back(kHex[b & 15u]); }
        ext = "extrnlid" + uuid;

        *reinterpret_cast<uint32_t*>(te + 0x08) = kTileLen;
        *reinterpret_cast<uint32_t*>(te + 0x0C) = kTile;
        *reinterpret_cast<uint32_t*>(te + 0x10) = kTile;
        *reinterpret_cast<uint32_t*>(te + 0x14) = 0x10000000u;
        *reinterpret_cast<void**>(te + 0x38)    = pixels.data();
        *reinterpret_cast<uintptr_t*>(off + 0x100) = reinterpret_cast<uintptr_t>(te);
        *reinterpret_cast<uintptr_t*>(off + 0x108) = reinterpret_cast<uintptr_t>(te + 0x48);
        *reinterpret_cast<uint32_t*>(off + 0x90)   = 1u;
        *reinterpret_cast<uint32_t*>(off + 0x94)   = 1u;
        *reinterpret_cast<const uint8_t**>(lvl + 0x68) = off;
        mip_sp = BoostSharedPtr{ lvl, nullptr };
        *reinterpret_cast<const BoostSharedPtr**>(mip + 0x68) = &mip_sp;
        *reinterpret_cast<const BoostSharedPtr**>(mip + 0x70) = &mip_sp + 1;
        std::memcpy(layer + g_csp_structs.pwlayer_uuid_lo, u, 16u);
        *reinterpret_cast<const uint8_t**>(layer + 0xB8) = mip;
        child_sp = BoostSharedPtr{ layer, nullptr };
        *reinterpret_cast<const BoostSharedPtr**>(root + g_csp_structs.pwlayer_children_beg) = &child_sp;
        *reinterpret_cast<const BoostSharedPtr**>(root + g_csp_structs.pwlayer_children_end) = &child_sp + 1;
    }
    Drawing(const Drawing&) = delete;
    Drawing& operator=(const Drawing&) = delete;

    // Writes this drawing's layers as a .clip file, at its own path or as a backup somewhere else.
    bool write_clip(const std::wstring& to) const {
        std::string err;
        if (!build_synthetic_test_clip(to, ext, { std::vector<uint8_t>(kTileLen, 0u) }, kTile, kTile, err)) return false;
        std::string sql = "UPDATE Layer SET LayerUuid = X'" + uuid + "';";
        return edit_clip_database(to, sql);
    }
    std::wstring file_name() const { return history_util::extract_filename(path); }
};

inline bool clip_belongs_to(const std::wstring& clip, const Drawing& d) {
    const auto maps = extract_layer_external_ids_from_clip(clip);
    return maps.size() == 1u && maps[0].layer_uuid_hex == d.uuid && maps[0].render_ext_id == d.ext;
}

// One engine with its own history folder.
struct Rig {
    std::wstring dir;
    TurboConfig  cfg{};
    TurboStats   stats{};
    std::unique_ptr<RunningFileHistoryEngine> eng;

    explicit Rig(const std::wstring& d) : dir(d) {
        cfg.enabled              = true;
        cfg.feature_file_history = true;
        wcsncpy_s(cfg.history_dir, 260, dir.c_str(), _TRUNCATE);
        start();
    }
    ~Rig() { if (eng) eng->shutdown(false); }

    void start() {
        eng = std::make_unique<RunningFileHistoryEngine>();
        eng->init(nullptr, cfg, &stats);
        eng->set_test_hooks(
            0x12345678ULL,
            [](void* slot, int32_t) -> uint8_t* { return slot ? *reinterpret_cast<uint8_t**>(slot) : nullptr; },
            [](void*) {});
        eng->set_test_pen_down(false);
        settle();
    }
    // Ends this run the way a crash does: the session is never marked as closed.
    void crash() {
        settle();
        eng->shutdown(false);
        eng.reset();
        sql_exec(db(), "UPDATE sessions SET clean_exit = 0, pid = 0;");
    }
    std::wstring db() const { return dir + L"\\history.db"; }
    void settle() { eng->wait_for_bg_idle_for_test(15000u); }

    void open_file(const std::wstring& p, bool write) {
        int token = 0;
        PwString s(p);
        eng->on_db_chunk_open_pre(&token, s.raw, write ? 0 : 1);
        eng->on_db_chunk_close_post(&token);
        settle();
    }
    void open(const Drawing& d) { open_file(d.path, false); }
    void save(const Drawing& d) { open_file(d.path, true); }

    void show(const Drawing& d) { eng->index_layer_tree_from_root_for_test(d.root); }
    void touch_tile(Drawing& d, uint8_t fill) {
        std::memset(d.pixels.data(), fill, d.pixels.size());
        eng->on_tile_lock_write(d.te);
    }
    void edit(Drawing& d, uint8_t fill) {
        show(d);
        touch_tile(d, fill);
        eng->flush_dirty_tiles_for_test();
        settle();
    }

    bool front_is(const Drawing& d) {
        std::string  id;
        std::wstring path;
        eng->get_active_document_for_test(id, path);
        return id == d.id && path == d.path;
    }
    bool label_is(const std::string& id, const std::wstring& path, const std::wstring& name) const {
        const std::string where = " FROM documents WHERE doc_id = '" + id + "';";
        return sql_text(db(), "SELECT file_path" + where) == wide_to_utf8(path) &&
               sql_text(db(), "SELECT display_name" + where) == wide_to_utf8(name);
    }
    bool label_ok(const Drawing& d) const { return label_is(d.id, d.path, d.file_name()); }
    int64_t commits(const Drawing& d) const {
        return sql_int(db(), "SELECT COUNT(*) FROM commits WHERE doc_id = '" + d.id + "';");
    }
    int64_t checkpoints(const std::string& id, const std::string& reason) const {
        return sql_int(db(), "SELECT COUNT(*) FROM checkpoints WHERE doc_id = '" + id + "' AND reason = '" + reason + "';");
    }
    int64_t newest_source_time(const Drawing& d, const std::string& reason) const {
        return sql_int(db(), "SELECT source_mtime FROM checkpoints WHERE doc_id = '" + d.id + "' AND reason = '" + reason +
                             "' ORDER BY checkpoint_id DESC LIMIT 1;");
    }
    // Every checkpoint in this drawing's history holds this drawing's layers.
    bool contents_ok(const Drawing& d) {
        size_t seen = 0u;
        for (const auto& s : eng->store().list_timeline_for_document(d.id)) {
            if (!s.is_checkpoint) continue;
            ++seen;
            if (!clip_belongs_to(eng->store().get_checkpoint_file_path(s.checkpoint_id), d)) return false;
        }
        return seen > 0u;
    }
};

// The drawing named in the header of the one emergency file in the folder.
inline std::string emergency_file_owner(const std::wstring& dir, bool delete_after) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*.ctem").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return {};
    FindClose(h);
    const std::wstring p = dir + L"\\" + fd.cFileName;
    std::vector<uint8_t> raw;
    std::string id;
    if (read_file_bytes(p, raw) && raw.size() >= sizeof(history_util::CtemHeaderPod)) {
        history_util::CtemHeaderPod hdr{};
        std::memcpy(&hdr, raw.data(), sizeof(hdr));
        hdr.doc_id[63] = '\0';
        id = hdr.doc_id;
    }
    if (delete_after) DeleteFileW(p.c_str());
    return id;
}

inline const PendingRecoveryItem* find_item(const std::vector<PendingRecoveryItem>& v, const std::string& id) {
    for (const auto& it : v) if (it.doc_id == id) return &it;
    return nullptr;
}

struct Checker {
    int         fails = 0;
    std::string where;
    void operator()(bool ok, const char* what) {
        if (ok) return;
        ++fails;
        std::printf("  [FAIL] %s%s%s\n", where.c_str(), where.empty() ? "" : ": ", what);
    }
};

// ---------------------------------------------------------------------------
// Two drawings open, the one that was opened first is edited again
// ---------------------------------------------------------------------------
inline void test_two_drawings(Checker& chk, const std::wstring& root, bool swapped) {
    chk.where = swapped ? "two drawings, B then A" : "two drawings, A then B";
    const std::wstring dir = root + (swapped ? L"\\pair_ba" : L"\\pair_ab");
    history_util::ensure_directory_recursive(dir + L"\\RecoveryBackup");
    Drawing a(dir + L"\\Drawing A.clip", 0x11);
    Drawing b(dir + L"\\Drawing B.clip", 0x83);
    Drawing& x = swapped ? b : a; // opened first, edited later
    Drawing& y = swapped ? a : b; // opened last
    chk(x.write_clip(x.path) && y.write_clip(y.path), "test files written");
    crash_hardening_tests::set_file_mtime_past_sec(x.path, 1000);
    crash_hardening_tests::set_file_mtime_past_sec(y.path, 500);

    Rig rig(dir + L"\\history");
    rig.open(x);
    rig.open(y);
    rig.edit(x, 0x21u);
    chk(rig.front_is(x), "the edited drawing is in front with its own file");
    chk(rig.commits(x) == 1 && rig.commits(y) == 0, "the edit is in the history of the edited drawing");

    // Named checkpoint
    crash_hardening_tests::set_file_mtime_past_sec(x.path, 900);
    chk(rig.eng->create_named_checkpoint(L"mark"), "named checkpoint accepted");
    rig.settle();
    chk(rig.checkpoints(x.id, "action:mark") == 1 && rig.checkpoints(y.id, "action:mark") == 0,
        "named checkpoint is in the history of the edited drawing");
    chk(rig.newest_source_time(x, "action:mark") == history_util::file_mtime_epoch_sec(x.path),
        "named checkpoint carries the time of its own file");
    chk(rig.contents_ok(x) && rig.contents_ok(y), "named checkpoint holds the right layers");
    chk(rig.label_ok(x) && rig.label_ok(y), "names and paths after the named checkpoint");
    rig.edit(x, 0x22u);
    chk(rig.commits(x) == 2 && rig.commits(y) == 0, "the next edit still goes to the same history");

    // The other file is opened again. Its checkpoint exists, so nothing tells the engine to look again.
    rig.open(y);
    rig.edit(x, 0x23u);
    chk(rig.front_is(x), "remembered match: the pair follows the edited drawing");

    // Background compaction
    rig.eng->run_idle_backup_for_test();
    rig.settle();
    chk(rig.checkpoints(x.id, "bg_compact") == 1 && rig.checkpoints(y.id, "bg_compact") == 0,
        "compaction is in the history of the edited drawing");
    chk(rig.newest_source_time(x, "bg_compact") == history_util::file_mtime_epoch_sec(x.path),
        "compaction carries the time of its own file");
    chk(rig.contents_ok(x) && rig.contents_ok(y), "compaction holds the right layers");
    chk(rig.label_ok(x) && rig.label_ok(y), "names and paths after the compaction");

    // Clip Studio's own backups that do not say which drawing they are for
    const std::wstring back_x = dir + L"\\RecoveryBackup\\one.clip";
    const std::wstring back_y = dir + L"\\RecoveryBackup\\two.clip";
    chk(x.write_clip(back_x) && pad_clip(back_x, 9000) && y.write_clip(back_y) && pad_clip(back_y, 21000), "backups written");
    rig.open(y);
    rig.open_file(back_x, true);
    chk(rig.checkpoints(x.id, "idle_structural") == 1 && rig.checkpoints(y.id, "idle_structural") == 0,
        "backup of the edited drawing is filed under it");
    rig.edit(x, 0x24u);
    rig.open_file(back_y, true);
    chk(rig.checkpoints(x.id, "idle_structural") == 1 && rig.checkpoints(y.id, "idle_structural") == 1,
        "backup of the drawing behind is filed under that one");
    chk(rig.contents_ok(x) && rig.contents_ok(y), "backups hold the right layers");
    chk(rig.label_ok(x) && rig.label_ok(y), "names and paths after the backups");

    // Unsaved strokes in one drawing while the other one is saved, then a crash
    rig.edit(x, 0x25u);
    chk(pad_clip(y.path, 5000), "other drawing changed on disk");
    rig.save(y);
    rig.show(x);
    rig.touch_tile(x, 0x26u);
    rig.eng->emergency_crash_flush_noexcept(INVALID_HANDLE_VALUE);
    chk(emergency_file_owner(rig.eng->store().emergency_sidecar_dir(), true) == x.id,
        "strokes rescued in a crash are filed under their own drawing");
    chk(rig.label_ok(x) && rig.label_ok(y), "names and paths after the save");

    // Crash recovery, with the other drawing saved later than the last edit
    rig.edit(x, 0x27u);
    rig.eng->run_idle_backup_for_test();
    rig.settle();
    rig.edit(x, 0x28u);
    crash_hardening_tests::set_file_mtime_past_sec(y.path, -600);
    rig.crash();
    rig.start();
    const auto items = rig.eng->store().find_unclean_crash_recoveries();
    const PendingRecoveryItem* it = find_item(items, x.id);
    chk(it != nullptr, "recovery is offered");
    chk(find_item(items, y.id) == nullptr, "no recovery for the drawing without edits");
    if (it) {
        chk(it->original_path == x.path && it->display_name == x.file_name(), "recovery has the right name and file");
        std::string err;
        const std::wstring out = dir + L"\\recovered.clip";
        chk(rig.eng->store().reconstruct_snapshot_to_clip(it->doc_id, it->latest_commit_id, it->latest_checkpoint_id, out, err) &&
            clip_belongs_to(out, x), "recovered copy holds the right layers");
    }

    // Export from the history browser
    for (const Drawing* d : { &x, &y }) {
        bool found = false;
        for (const auto& doc : rig.eng->store().list_documents()) {
            if (doc.doc_id != d->id) continue;
            found = doc.display_name == d->file_name() && doc.file_path == d->path;
            const auto snaps = rig.eng->store().list_timeline_for_document(doc.doc_id);
            std::string err;
            const std::wstring out = dir + L"\\exported.clip";
            chk(!snaps.empty() && rig.eng->store().reconstruct_snapshot_to_clip(
                    doc.doc_id, snaps[0].commit_id, snaps[0].checkpoint_id, out, err) && clip_belongs_to(out, *d),
                "exported copy holds the right layers");
        }
        chk(found, "the browser lists the drawing under its own name");
    }
}

// ---------------------------------------------------------------------------
// Save As: the drawing goes on in the new file, with a history and a name of its own
// ---------------------------------------------------------------------------
inline void test_save_as(Checker& chk, const std::wstring& root) {
    chk.where = "save as";
    const std::wstring dir = root + L"\\save_as";
    history_util::ensure_directory_recursive(dir);
    Drawing old_file(dir + L"\\Old name.clip", 0x31);
    Drawing new_file(dir + L"\\New name.clip", 0x31); // same layers
    chk(old_file.write_clip(old_file.path), "test file written");
    Rig rig(dir + L"\\history");
    rig.open(old_file);
    rig.edit(old_file, 0x41u);
    chk(rig.front_is(old_file) && rig.commits(old_file) == 1, "edits before Save As are in the first history");

    chk(new_file.write_clip(new_file.path) && pad_clip(new_file.path, 3000), "new file written");
    {
        // A flush while the file is still being written can only find the first history. It must not stay there.
        int token = 0;
        PwString s(new_file.path);
        rig.eng->on_db_chunk_open_pre(&token, s.raw, 0);
        rig.edit(old_file, 0x43u);
        chk(rig.commits(old_file) == 2, "an edit during the save is kept in the first history");
        rig.eng->on_db_chunk_close_post(&token);
        rig.settle();
    }
    rig.edit(old_file, 0x42u); // the same canvas in memory
    chk(rig.front_is(new_file), "after Save As the new file is in front");
    chk(rig.commits(old_file) == 2 && rig.commits(new_file) == 1, "edits after Save As are in the new history");
    chk(rig.label_ok(old_file) && rig.label_ok(new_file), "both histories have their own name");
    rig.eng->run_idle_backup_for_test();
    rig.settle();
    chk(rig.checkpoints(new_file.id, "bg_compact") == 1 && rig.checkpoints(old_file.id, "bg_compact") == 0,
        "compaction follows the new file");
}

// ---------------------------------------------------------------------------
// A canvas that was never saved, next to a saved drawing
// ---------------------------------------------------------------------------
inline void test_unsaved_canvas(Checker& chk, const std::wstring& root) {
    chk.where = "unsaved canvas";
    const std::wstring dir = root + L"\\unsaved";
    history_util::ensure_directory_recursive(dir + L"\\RecoveryBackup");
    Drawing saved(dir + L"\\Saved.clip", 0x51);
    Drawing fresh(dir + L"\\never written.clip", 0xA1);
    chk(saved.write_clip(saved.path), "test file written");
    Rig rig(dir + L"\\history");
    rig.open(saved);
    rig.edit(saved, 0x61u);
    chk(rig.front_is(saved), "saved drawing in front");

    // The new canvas has no history yet, so nothing of it may land in the saved drawing's
    rig.edit(fresh, 0x62u);
    std::string  id;
    std::wstring path;
    rig.eng->get_active_document_for_test(id, path);
    chk(id.empty() && path.empty(), "a canvas without a history does not borrow another drawing's name");
    chk(!rig.eng->create_named_checkpoint(L"mark"), "named checkpoint is refused without a known file");
    rig.touch_tile(fresh, 0x63u);
    rig.eng->emergency_crash_flush_noexcept(INVALID_HANDLE_VALUE);
    chk(emergency_file_owner(rig.eng->store().emergency_sidecar_dir(), true).empty(), "no rescue file in another drawing's name");
    rig.settle();
    chk(rig.commits(saved) == 1 && rig.checkpoints(saved.id, "action:mark") == 0, "saved drawing's history is untouched");

    // Clip Studio's backup of it, first without and then with RecoveryInfo
    const std::wstring plain = dir + L"\\RecoveryBackup\\plain.clip";
    chk(fresh.write_clip(plain), "backup written");
    rig.open_file(plain, true);
    const std::string plain_id = history_util::unsaved_canvas_doc_id(L"plain");
    chk(rig.label_is(plain_id, L"Unsaved\\plain.clip", L"plain.clip"), "backup without RecoveryInfo gets its own history");
    const std::wstring named = dir + L"\\RecoveryBackup\\stem.clip";
    chk(fresh.write_clip(named) && add_recovery_info(named, L"", L"Canvas 7"), "backup with RecoveryInfo written");
    rig.open_file(named, true);
    const std::string named_id = history_util::unsaved_canvas_doc_id(L"stem");
    chk(rig.label_is(named_id, L"Unsaved\\Canvas 7.clip", L"Canvas 7.clip"), "backup with RecoveryInfo carries the canvas name");
    rig.edit(fresh, 0x64u);
    chk(rig.commits(saved) == 1, "edits of the canvas stay out of the saved drawing's history");
    chk(rig.label_ok(saved) && rig.contents_ok(saved), "saved drawing keeps its name and contents");
    rig.eng->get_active_document_for_test(id, path);
    chk((id == plain_id || id == named_id) && history_util::is_unsaved_canvas_path(path), "the canvas is in front under its own label");
    chk(!rig.eng->create_named_checkpoint(L"mark"), "named checkpoint is still refused: there is no file");

    // A backup of the saved drawing behind it, while the unsaved canvas is in front
    const std::wstring behind = dir + L"\\RecoveryBackup\\behind.clip";
    chk(saved.write_clip(behind) && pad_clip(behind, 7000), "backup of the saved drawing written");
    rig.open_file(behind, true);
    chk(rig.checkpoints(saved.id, "idle_structural") == 1 && rig.label_ok(saved) && rig.contents_ok(saved),
        "backup of the saved drawing is filed under its own name");

    // Back to the saved drawing
    rig.edit(saved, 0x65u);
    chk(rig.front_is(saved) && rig.commits(saved) == 2, "switching back finds the saved drawing and its file again");
}

// ---------------------------------------------------------------------------
// The pair and the store refuse a path that belongs to another history
// ---------------------------------------------------------------------------
inline void test_store_rule(Checker& chk, const std::wstring& root) {
    using namespace history_util;
    chk.where = "store rule";
    const std::wstring dir  = root + L"\\rule";
    const std::wstring db   = dir + L"\\history.db";
    const std::wstring p1   = dir + L"\\One.clip";
    const std::wstring p2   = dir + L"\\Two.clip";
    const std::string  id1  = doc_id_from_path(p1);
    const std::string  id2  = doc_id_from_path(p2);
    const std::string  idu  = unsaved_canvas_doc_id(L"backup stem");

    chk(path_matches_doc_id(id1, p1) && !path_matches_doc_id(id1, p2) && !path_matches_doc_id(id1, L"") &&
        !path_matches_doc_id("", p1), "a path belongs to one id");
    std::wstring slashes = p1;
    for (auto& c : slashes) if (c == L'\\') c = L'/';
    chk(path_matches_doc_id(id1, slashes), "slashes make no difference");
    chk(path_matches_doc_id(idu, unsaved_canvas_path(L"Canvas 1")) && !is_unsaved_canvas_path(dir + L"\\Unsaved\\x.clip"),
        "unsaved canvases are recognised by their label only");

    ActiveDocument pair;
    pair.set(id1, p1);
    chk(pair.id() == id1 && pair.path() == p1, "pair keeps a matching path");
    pair.set(id1, p2);
    chk(pair.id() == id1 && pair.path().empty(), "pair drops another drawing's path");
    pair.set(idu, unsaved_canvas_path(L"Canvas 1"));
    chk(pair.path() == unsaved_canvas_path(L"Canvas 1"), "pair keeps an unsaved canvas's label");

    HistoryJournalStore st;
    std::string err;
    chk(st.open(dir, err), "store opens");
    auto label = [&](const std::string& id) {
        return utf8_to_wide(sql_text(db, "SELECT file_path || '|' || display_name FROM documents WHERE doc_id = '" + id + "';"));
    };
    auto save_epoch = [&](const std::string& id) {
        return sql_int(db, "SELECT last_save_epoch FROM documents WHERE doc_id = '" + id + "';");
    };
    st.upsert_document(id1, p1, false);
    chk(label(id1) == p1 + L"|One.clip", "matching path is stored");
    st.upsert_document(id1, p2, true);
    chk(label(id1) == p1 + L"|One.clip" && save_epoch(id1) == 0, "mismatch changes neither name, path nor save date");
    chk(st.register_checkpoint(id1, p2, dir + L"\\cp1.clip", "bg_compact", 5) > 0 && label(id1) == p1 + L"|One.clip",
        "a checkpoint cannot rename its history");
    chk(st.register_checkpoint(id1, L"", dir + L"\\cp2.clip", "bg_compact", 0) > 0 && label(id1) == p1 + L"|One.clip",
        "a checkpoint without a path leaves the name alone");
    st.upsert_document(id1, unsaved_canvas_path(L"Canvas 1"), false);
    chk(label(id1) == p1 + L"|One.clip", "an unsaved label does not replace a file");
    chk(st.document_path(id1) == p1, "store knows the file");

    st.upsert_document(id2, p1, false);
    chk(label(id2) == L"|Unknown drawing" && st.document_path(id2).empty(), "a new row with a foreign path starts without a name");
    st.upsert_document(id2, p2, false);
    chk(label(id2) == p2 + L"|Two.clip", "opening the real file sets the right name");

    st.upsert_document(idu, unsaved_canvas_path(L"Canvas 1"), false);
    chk(label(idu) == L"Unsaved\\Canvas 1.clip|Canvas 1.clip", "unsaved canvas is stored");
    st.upsert_document(idu, unsaved_canvas_path(L"Canvas 2"), false);
    chk(label(idu) == L"Unsaved\\Canvas 2.clip|Canvas 2.clip", "unsaved canvas can be renamed");
    st.close(true);
}

// ---------------------------------------------------------------------------
// Rows that an older version left with another drawing's name
// ---------------------------------------------------------------------------
inline void test_repair(Checker& chk, const std::wstring& root) {
    using namespace history_util;
    chk.where = "repair";
    const std::wstring dir  = root + L"\\repair";
    const std::wstring hist = dir + L"\\history";
    const std::wstring db   = hist + L"\\history.db";
    ensure_directory_recursive(dir);
    Drawing a(dir + L"\\Swap A.clip", 0x12), b(dir + L"\\Swap B.clip", 0x34), c(dir + L"\\From backup.clip", 0x56),
            d(dir + L"\\Lost.clip", 0x78), e(dir + L"\\Fine.clip", 0x9A);
    const std::string idu = unsaved_canvas_doc_id(L"Canvas 3");

    std::string err;
    auto dump = [&]() {
        return sql_text(db, "SELECT group_concat(doc_id || '|' || file_path || '|' || display_name || '|' || last_open_utc || '|' || last_save_epoch, '\n') "
                            "FROM (SELECT * FROM documents ORDER BY doc_id);");
    };
    auto counts = [&]() {
        return sql_text(db, "SELECT (SELECT COUNT(*) FROM checkpoints) || '/' || (SELECT COUNT(*) FROM commits) || '/' || "
                            "(SELECT group_concat(checkpoint_id || doc_id || file_path) FROM checkpoints);");
    };
    auto label = [&](const std::string& id) {
        return utf8_to_wide(sql_text(db, "SELECT file_path || '|' || display_name FROM documents WHERE doc_id = '" + id + "';"));
    };
    auto label_of = [](const Drawing& x) { return x.path + L"|" + x.file_name(); };
    auto spoil = [&](const std::string& id, const std::wstring& path) {
        sql_exec(db, "UPDATE documents SET file_path = " + sql_quoted(path) + ", display_name = " + sql_quoted(extract_filename(path)) +
                     " WHERE doc_id = '" + id + "';");
    };

    const std::wstring back_c = dir + L"\\back_c.clip", back_d = dir + L"\\back_d.clip", back_u = dir + L"\\back_u.clip";
    chk(c.write_clip(back_c) && add_recovery_info(back_c, c.path, L"From backup") &&
        d.write_clip(back_d) && add_recovery_info(back_d, dir + L"\\Somebody else.clip", L"Lost") &&
        a.write_clip(back_u) && add_recovery_info(back_u, L"", L"Canvas 3"), "backups written");
    {
        HistoryJournalStore st;
        chk(st.open(hist, err), "store opens");
        for (const Drawing* x : { &a, &b, &e }) st.register_checkpoint(x->id, x->path, x->path, "open", 100);
        st.register_checkpoint(c.id, c.path, back_c, "idle_structural", 100);
        st.register_checkpoint(c.id, c.path, dir + L"\\deleted.clip", "bg_compact", 100);
        st.register_checkpoint(d.id, d.path, back_d, "idle_structural", 100);
        st.register_checkpoint(idu, unsaved_canvas_path(L"Canvas 3"), back_u, "idle_structural", 100);
        st.append_tile_commit(a.id, 1, 2, true, {});
        st.close(true);
    }
    auto spoil_all = [&]() {
        spoil(a.id, b.path);
        spoil(b.id, a.path);
        spoil(c.id, e.path);
        spoil(d.id, e.path);
        spoil(idu, e.path);
        sql_exec(db, "UPDATE documents SET display_name = 'kept as it is' WHERE doc_id = '" + e.id + "';");
    };
    spoil_all();
    const std::string counts_before = counts();

    auto read_info = [](const std::wstring& clip, std::wstring& file, std::wstring& canvas) {
        std::vector<ClipLayerExternalMap> layers;
        bool has = false;
        return RunningFileHistoryEngine::extract_clip_metadata_public(clip, layers, file, canvas, has) && has;
    };
    {
        HistoryJournalStore st;
        chk(st.open(hist, err), "store opens again");

        // Reading is safe even before the repair has run
        for (const auto& doc : st.list_documents()) {
            if (doc.doc_id == a.id) chk(doc.file_path.empty() && doc.display_name == kUnknownDrawingName, "a wrong name is never shown");
        }

        const auto r1 = st.repair_document_identities(read_info, [] { return true; });
        chk(r1.wrong == 5u && r1.from_rows == 2u && r1.from_recovery == 2u && r1.unknown == 1u && r1.changed && !r1.out_of_time,
            "repair counts");
        chk(label(a.id) == label_of(a) && label(b.id) == label_of(b), "found through another row");
        chk(label(c.id) == label_of(c), "found through RecoveryInfo");
        chk(label(idu) == L"Unsaved\\Canvas 3.clip|Canvas 3.clip", "unsaved canvas found through RecoveryInfo");
        chk(label(d.id) == L"|Unknown drawing", "not found: no name instead of a wrong one");
        chk(label(e.id) == e.path + L"|kept as it is", "a right row is not touched");
        chk(counts() == counts_before, "checkpoints and commits are not touched");

        const std::string after = dump();
        const auto r2 = st.repair_document_identities(read_info, [] { return true; });
        chk(!r2.changed && r2.wrong == 0u && dump() == after, "a second run changes nothing");

        // Told to stop at once: nothing is written, and the wrong names are still not shown
        spoil_all();
        const std::string spoiled = dump();
        const auto r0 = st.repair_document_identities(read_info, [] { return false; });
        chk(r0.out_of_time && !r0.changed && dump() == spoiled, "the first pass stops when it is told to");
        for (const auto& doc : st.list_documents()) {
            if (doc.doc_id == a.id) chk(doc.display_name == kUnknownDrawingName, "wrong names stay hidden until the next start");
        }

        // Out of time after the first pass: wrong names are gone all the same, and the next start finishes the job
        int asked = 0;
        const auto r3 = st.repair_document_identities(read_info, [&] { return ++asked <= 5; });
        chk(r3.out_of_time && label(a.id) == label_of(a) && label(c.id) == L"|Unknown drawing", "out of time: wrong names are removed first");
        const auto r4 = st.repair_document_identities(read_info, [] { return true; });
        chk(r4.changed && label(c.id) == label_of(c), "the next start finds the rest");

        st.upsert_document(d.id, d.path, false);
        chk(label(d.id) == label_of(d), "opening the real file sets the name");
        st.close(true);
    }

    // The engine does it by itself at the start
    spoil_all();
    Rig rig(hist);
    chk(label(a.id) == label_of(a) && label(b.id) == label_of(b) && label(c.id) == label_of(c) &&
        label(d.id) == L"|Unknown drawing", "the engine repairs at the start");
}

// ---------------------------------------------------------------------------
// Recovery while the name or path in the database is missing or wrong
// ---------------------------------------------------------------------------
inline void test_recovery_without_path(Checker& chk, const std::wstring& root) {
    chk.where = "recovery";
    const std::wstring dir = root + L"\\recovery";
    history_util::ensure_directory_recursive(dir);
    Drawing x(dir + L"\\Mine.clip", 0x15);
    Drawing y(dir + L"\\Other.clip", 0x47);
    chk(x.write_clip(x.path) && y.write_clip(y.path), "test files written");
    crash_hardening_tests::set_file_mtime_past_sec(x.path, 1000);
    Rig rig(dir + L"\\history");
    rig.open(x);
    rig.edit(x, 0x71u);
    rig.crash();
    crash_hardening_tests::set_file_mtime_past_sec(y.path, -600); // saved after the last edit

    auto offered = [&](const std::wstring& stored_path, const char* what) {
        sql_exec(rig.db(), "UPDATE documents SET file_path = " + sql_quoted(stored_path) + ", display_name = " +
                           sql_quoted(history_util::extract_filename(stored_path)) + " WHERE doc_id = '" + x.id + "';");
        HistoryJournalStore st;
        std::string err;
        chk(st.open(rig.dir, err), "store opens");
        const auto items = st.find_unclean_crash_recoveries();
        const PendingRecoveryItem* it = find_item(items, x.id);
        chk(it != nullptr, what);
        if (it) {
            chk(it->original_path.empty() && it->display_name == history_util::kUnknownDrawingName &&
                RunningFileHistoryEngine::recovered_copy_stem(it->display_name) == L"Unknown drawing", "the copy gets no wrong name");
            const std::wstring out = dir + L"\\Unknown drawing_test.clip";
            chk(st.reconstruct_snapshot_to_clip(it->doc_id, it->latest_commit_id, it->latest_checkpoint_id, out, err) &&
                clip_belongs_to(out, x), "the copy holds the right layers");
        }
        st.close(true);
    };
    offered(L"", "offered when the file is not known");
    offered(y.path, "offered when the stored path is another drawing that was saved later");

    // An interrupted save of a drawing whose file is not known
    const std::wstring guard = rig.dir + L"\\atomic_guard\\" + utf8_to_wide(y.id) + L".pre_save.clip";
    chk(y.write_clip(guard), "guard file written");
    HistoryJournalStore st;
    std::string err;
    chk(st.open(rig.dir, err), "store opens");
    const auto items = st.find_unclean_crash_recoveries();
    const PendingRecoveryItem* it = find_item(items, y.id);
    chk(it && it->display_name == history_util::kUnknownDrawingName && it->atomic_backup_path == guard,
        "an interrupted save is offered without a name");
    st.close(true);
}

// Cuts the link to the database at the end of the file, as in a file that is still being written. Returns the link.
inline std::vector<uint8_t> unfinish_clip(const std::wstring& clip) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(clip, raw) || raw.size() < 96u) return {};
    std::vector<uint8_t> link(raw.begin() + 0x30, raw.begin() + 0x38);
    std::memset(raw.data() + 0x30, 0, 8u);
    write_file_bytes(clip, raw.data(), raw.size());
    return link;
}

inline bool finish_clip(const std::wstring& clip, const std::vector<uint8_t>& link) {
    std::vector<uint8_t> raw;
    if (link.size() != 8u || !read_file_bytes(clip, raw) || raw.size() < 96u) return false;
    std::memcpy(raw.data() + 0x30, link.data(), 8u);
    return write_file_bytes(clip, raw.data(), raw.size());
}

// ---------------------------------------------------------------------------
// A save date that came from another drawing together with its path
// ---------------------------------------------------------------------------
inline void test_foreign_save_date(Checker& chk, const std::wstring& root) {
    chk.where = "save date";
    const std::wstring dir = root + L"\\save_date";
    history_util::ensure_directory_recursive(dir);
    Drawing x(dir + L"\\Edited.clip", 0x19); // saved, then edited, then the crash
    Drawing z(dir + L"\\Saved.clip", 0x59);  // edited, then saved, then the crash
    Drawing y(dir + L"\\Other.clip", 0x99);
    chk(x.write_clip(x.path) && z.write_clip(z.path) && y.write_clip(y.path), "test files written");
    for (const Drawing* d : { &x, &z, &y }) crash_hardening_tests::set_file_mtime_past_sec(d->path, 5000);

    const std::wstring hist = dir + L"\\history";
    const std::wstring db   = hist + L"\\history.db";
    const int64_t now = history_util::utc_now_epoch_sec();
    std::string err;
    {
        HistoryJournalStore st;
        chk(st.open(hist, err), "store opens");
        const int64_t cx = st.register_checkpoint(x.id, x.path, x.path, "save", 1);
        const int64_t cz = st.register_checkpoint(z.id, z.path, z.path, "save", 1);
        st.append_tile_commit(x.id, cx, 2, true, {}, nullptr, nullptr, nullptr, nullptr, now - 100);
        st.append_tile_commit(z.id, cz, 2, true, {}, nullptr, nullptr, nullptr, nullptr, now - 100);
        st.close(true);
    }
    auto at = [](int64_t t) { return std::to_string(t); };
    auto spoil = [&]() {
        sql_exec(db, "UPDATE sessions SET clean_exit = 0, pid = 0;");
        sql_exec(db, "UPDATE checkpoints SET created_epoch = " + at(now - 200) + ", created_utc = 'x saved' WHERE doc_id = '" + x.id + "';"
                     "UPDATE checkpoints SET created_epoch = " + at(now - 50) + ", created_utc = 'z saved' WHERE doc_id = '" + z.id + "';"
                     "UPDATE documents SET file_path = " + sql_quoted(y.path) + ", display_name = 'Other.clip', last_save_utc = 'y saved', "
                     "last_save_epoch = " + at(now) + ";");
    };
    auto check_offers = [&](HistoryJournalStore& st, const char* missing, const char* extra) {
        const auto items = st.find_unclean_crash_recoveries();
        chk(find_item(items, x.id) != nullptr, missing);
        chk(find_item(items, z.id) == nullptr, extra);
    };
    spoil();
    HistoryJournalStore st;
    chk(st.open(hist, err), "store opens again");
    check_offers(st, "another drawing's save date does not hide the recovery", "a drawing saved after its last stroke is not offered");

    st.repair_document_identities([](const std::wstring&, std::wstring&, std::wstring&) { return false; }, [] { return true; });
    auto dates = [&](const Drawing& d) {
        return sql_text(db, "SELECT last_save_epoch || '/' || last_save_utc FROM documents WHERE doc_id = '" + d.id + "';");
    };
    chk(dates(x) == at(now - 200) + "/x saved" && dates(z) == at(now - 50) + "/z saved", "the repair restores the own save date");
    check_offers(st, "offered after the repair", "still not offered after the repair");

    // Opening the real files gives the rows their path back, and with it the date in the row counts again
    st.upsert_document(x.id, x.path, false);
    st.upsert_document(z.id, z.path, false);
    check_offers(st, "offered with the path back", "still not offered with the path back");

    // Never saved in this history
    sql_exec(db, "UPDATE checkpoints SET reason = 'open' WHERE doc_id = '" + x.id + "';");
    spoil();
    st.repair_document_identities([](const std::wstring&, std::wstring&, std::wstring&) { return false; }, [] { return true; });
    chk(dates(x) == "0/", "no save checkpoint: no save date");
    st.close(true);
}

// ---------------------------------------------------------------------------
// Save As over a file that already has a history with the same layers
// ---------------------------------------------------------------------------
inline void test_save_as_over_existing(Checker& chk, const std::wstring& root) {
    chk.where = "save as over an existing file";
    const std::wstring dir = root + L"\\save_over";
    history_util::ensure_directory_recursive(dir);
    Drawing first(dir + L"\\First.clip", 0x3A);
    Drawing target(dir + L"\\Target.clip", 0x3A);
    chk(first.write_clip(first.path) && target.write_clip(target.path) && pad_clip(target.path, 2000), "test files written");
    Rig rig(dir + L"\\history");
    rig.open(target);
    rig.open(first);
    rig.edit(first, 0x41u);
    chk(rig.commits(first) == 1 && rig.commits(target) == 0, "before Save As the first file gets the edits");

    // The checkpoint of the new file is still on its way when the next stroke comes
    chk(pad_clip(target.path, 9000), "new contents written");
    const auto link = unfinish_clip(target.path);
    int token = 0;
    PwString s(target.path);
    rig.eng->on_db_chunk_open_pre(&token, s.raw, 0);
    rig.eng->on_db_chunk_close_post(&token);
    rig.show(first);
    rig.touch_tile(first, 0x42u);
    rig.eng->flush_dirty_tiles_for_test();
    chk(finish_clip(target.path, link), "new file finished");
    rig.settle();
    chk(rig.commits(first) == 1 && rig.commits(target) == 1, "a stroke before the checkpoint is done goes to the new file");
    chk(rig.checkpoints(target.id, "save") == 1 &&
        sql_int(rig.db(), "SELECT checkpoint_id FROM commits WHERE doc_id = '" + target.id + "';") ==
        sql_int(rig.db(), "SELECT checkpoint_id FROM checkpoints WHERE doc_id = '" + target.id + "' AND reason = 'save';"),
        "and is stored on top of the new contents");
    chk(rig.label_ok(first) && rig.label_ok(target), "both keep their name");
}

// ---------------------------------------------------------------------------
// Hot reload while the worker is busy
// ---------------------------------------------------------------------------
inline void test_worker_restart(Checker& chk, const std::wstring& root) {
    chk.where = "worker restart";
    const std::wstring dir = root + L"\\restart";
    history_util::ensure_directory_recursive(dir);
    Drawing x(dir + L"\\Drawn.clip", 0x1C);
    Drawing y(dir + L"\\Saving.clip", 0x5C);
    chk(x.write_clip(x.path) && y.write_clip(y.path), "test files written");
    Rig rig(dir + L"\\history");
    rig.open(y);
    rig.open(x);
    rig.edit(x, 0x11u);

    auto save_unfinished = [&](const Drawing& d) {
        chk(pad_clip(d.path, 4000), "new contents written");
        auto link = unfinish_clip(d.path);
        int token = 0;
        PwString s(d.path);
        rig.eng->on_db_chunk_open_pre(&token, s.raw, 0);
        rig.eng->on_db_chunk_close_post(&token);
        return link;
    };
    auto stroke = [&](uint8_t fill) {
        rig.show(x);
        rig.touch_tile(x, fill);
        rig.eng->flush_dirty_tiles_for_test();
    };

    // The worker waits for a file that is still being written; an edit is queued behind it
    auto link = save_unfinished(y);
    stroke(0x12u);
    Sleep(60);
    uint64_t t0 = GetTickCount64();
    chk(rig.eng->restart_worker_for_test(4000u), "the worker is replaced");
    chk(GetTickCount64() - t0 < 1500ULL, "without waiting for the queue");
    chk(rig.commits(x) == 2, "the queued edit is written before the old worker ends");
    chk(finish_clip(y.path, link), "file finished");
    rig.settle();
    chk(rig.checkpoints(y.id, "save") == 1, "the interrupted checkpoint is made by the new worker");

    // A checkpoint with an edit of the same drawing behind it keeps its place
    link = save_unfinished(x);
    stroke(0x13u);
    std::thread writer([&] { Sleep(300); finish_clip(x.path, link); });
    chk(rig.eng->restart_worker_for_test(4000u), "the worker is replaced after the checkpoint");
    writer.join();
    rig.settle();
    chk(rig.checkpoints(x.id, "save") == 1 && rig.commits(x) == 3, "checkpoint and edit are both there");
    chk(sql_int(rig.db(), "SELECT checkpoint_id FROM commits WHERE doc_id = '" + x.id + "' ORDER BY commit_id DESC LIMIT 1;") ==
        sql_int(rig.db(), "SELECT checkpoint_id FROM checkpoints WHERE doc_id = '" + x.id + "' AND reason = 'save';"),
        "the edit is stored on top of the checkpoint");

    // The old worker is stuck longer than the reload waits
    {
        auto held = rig.eng->store().lock_for_test();
        stroke(0x14u);
        Sleep(60);
        chk(!rig.eng->restart_worker_for_test(50u), "a stuck worker is not replaced yet");
    }
    Sleep(200);
    stroke(0x15u);
    rig.settle();
    chk(rig.commits(x) == 5, "the new worker starts once the old one is gone, and no edit is lost");

    // The same, but nobody draws afterwards: a timer starts the new worker
    {
        rig.eng->ensure_msg_window_for_test();
        auto held = rig.eng->store().lock_for_test();
        stroke(0x17u);
        Sleep(60);
        chk(!rig.eng->restart_worker_for_test(50u), "stuck again");
    }
    for (const uint64_t end = GetTickCount64() + 3000ULL;
         rig.eng->worker_restart_due_for_test() && GetTickCount64() < end; Sleep(20)) {
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
    }
    chk(!rig.eng->worker_restart_due_for_test(), "the new worker starts without another edit");
    rig.settle();
    chk(rig.commits(x) == 6, "the edit before the stop is there");
    rig.edit(x, 0x16u);
    chk(rig.commits(x) == 7 && rig.label_ok(x) && rig.label_ok(y), "the session goes on");
}

inline int run_history_identity_tests() {
    std::printf("\n=== HISTORY IDENTITY (own name, own file, own contents) ===\n");
    Checker chk;
    if (!WinSqlite3Api::get().ready()) {
        std::printf("  [SKIP] winsqlite3.dll not available\n");
        return 0;
    }
    wchar_t td[MAX_PATH]{};
    GetTempPathW(MAX_PATH, td);
    const std::wstring root = std::wstring(td) + L"csp_turbo_identity_tests_" + std::to_wstring(GetCurrentProcessId());
    crash_hardening_tests::del_tree_recursive(root);
    history_util::ensure_directory_recursive(root);

    test_two_drawings(chk, root, false);
    test_two_drawings(chk, root, true);
    test_save_as(chk, root);
    test_unsaved_canvas(chk, root);
    test_store_rule(chk, root);
    test_repair(chk, root);
    test_recovery_without_path(chk, root);
    test_foreign_save_date(chk, root);
    test_save_as_over_existing(chk, root);
    test_worker_restart(chk, root);

    crash_hardening_tests::del_tree_recursive(root);
    if (chk.fails == 0) std::printf("  [PASS] History identity suite\n");
    else                std::printf("  [FAIL] History identity suite: %d failure(s)\n", chk.fails);
    return chk.fails;
}

} // namespace history_identity_tests
