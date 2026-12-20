#include "c_api_test_support.hpp"

namespace c_api_test_support {

void CustomAggStep(sqlite3_context* ctx, int argc,
                   sqlite3_value** argv) {  // NOLINT(misc-const-correctness)
  auto* state = static_cast<AggSumState*>(
      sqlite3_aggregate_context(ctx, static_cast<int>(sizeof(AggSumState))));
  if (state == nullptr || argc != 1) {
    return;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_NULL) {
    state->sum += sqlite3_value_int64(argv[0]);
    state->count += 1;
  }
}

void CustomAggFinal(sqlite3_context* ctx) {
  const auto* state = static_cast<const AggSumState*>(sqlite3_aggregate_context(ctx, 0));
  if (state == nullptr || state->count == 0) {
    // Distinguish 0-row finalization cleanly to prove xFinal is always invoked on 0 rows.
    sqlite3_result_text(ctx, "EMPTY", -1, SQLITE_STATIC);
    return;
  }
  sqlite3_result_int64(ctx, state->sum * 10 + state->count);
}

void CustomScalarWithAux(sqlite3_context* ctx, int argc,
                         sqlite3_value** argv) {  // NOLINT(misc-const-correctness)
  if (argc != 1) {
    sqlite3_result_error(ctx, "expected 1 argument", -1);
    return;
  }
  const auto* bias = static_cast<const int*>(sqlite3_user_data(ctx));
  const auto* deleted_count = static_cast<const int*>(sqlite3_get_auxdata(ctx, 0));
  if (deleted_count == nullptr) {
    auto* marker = new int(7);
    sqlite3_set_auxdata(ctx, 0, marker, [](void* p) { delete static_cast<int*>(p); });
    deleted_count = static_cast<const int*>(sqlite3_get_auxdata(ctx, 0));
  }
  const int aux_val = deleted_count != nullptr ? *deleted_count : 0;
  if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    sqlite3_result_null(ctx);
    return;
  }
  sqlite3_result_int64(ctx, sqlite3_value_int64(argv[0]) + (bias != nullptr ? *bias : 0) + aux_val);
}

void CustomErrorFunc(sqlite3_context* ctx, int /*argc*/, sqlite3_value** /*argv*/) {
  sqlite3_result_error(ctx, "custom boom", -1);
  sqlite3_result_error_code(ctx, SQLITE_CONSTRAINT);
}

int ReverseCollation(void* arg, int len1, const void* s1, int len2, const void* s2) {
  auto* calls = static_cast<int*>(arg);
  if (calls != nullptr) {
    ++(*calls);
  }
  const int min_len = len1 < len2 ? len1 : len2;
  int cmp = min_len > 0 ? std::memcmp(s1, s2, static_cast<std::size_t>(min_len)) : 0;
  if (cmp == 0) {
    cmp = len1 - len2;
  }
  return -cmp;
}

int TestVtabConnect(sqlite3* db, void* pAux, int, const char* const*, sqlite3_vtab** ppVTab,
                    char**) {
  if (const int rc = sqlite3_declare_vtab(db, "CREATE TABLE x(label TEXT)"); rc != SQLITE_OK) {
    return rc;
  }
  auto* v = new CVtabHandle();
  v->store = static_cast<CVtabTestStore*>(pAux);
  v->db = db;
  *ppVTab = &v->base;
  return SQLITE_OK;
}

int TestVtabBestIndex(sqlite3_vtab*, sqlite3_index_info* info) {
  for (int i = 0; i < info->nConstraint; ++i) {
    if (info->aConstraint[i].usable && info->aConstraint[i].iColumn == 0 &&
        info->aConstraint[i].op == SQLITE_INDEX_CONSTRAINT_EQ) {
      info->idxNum = 1;
      info->idxStr = sqlite3_mprintf("eq_label");
      info->needToFreeIdxStr = 1;
      info->aConstraintUsage[i].argvIndex = 1;
      info->estimatedCost = 5.0;
      info->estimatedRows = 1;
      return SQLITE_OK;
    }
  }
  info->idxNum = 0;
  return SQLITE_OK;
}

int TestVtabDisconnect(sqlite3_vtab* pVTab) {
  delete reinterpret_cast<CVtabHandle*>(pVTab);
  return SQLITE_OK;
}

int TestVtabDestroy(sqlite3_vtab* pVTab) {  // NOLINT(misc-const-correctness)
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  if (v->store != nullptr) {
    ++v->store->vtab_destroyed;
    v->store->rows.clear();
  }
  delete v;
  return SQLITE_OK;
}

int TestVtabOpen(sqlite3_vtab*, sqlite3_vtab_cursor** ppCursor) {
  auto* c = new CVtabCursorHandle();
  *ppCursor = &c->base;
  return SQLITE_OK;
}

int TestVtabClose(sqlite3_vtab_cursor* pCursor) {
  delete reinterpret_cast<CVtabCursorHandle*>(pCursor);
  return SQLITE_OK;
}

int TestVtabFilter(sqlite3_vtab_cursor* pCursor, int idxNum, const char* idxStr, int argc,
                   sqlite3_value** argv) {  // NOLINT(misc-const-correctness)
  auto* c = reinterpret_cast<CVtabCursorHandle*>(pCursor);
  const auto* v = reinterpret_cast<const CVtabHandle*>(pCursor->pVtab);
  c->snapshot.clear();
  c->pos = 0U;
  std::string wanted;
  bool filter_eq = false;
  if (idxNum == 1 && idxStr != nullptr && std::strcmp(idxStr, "eq_label") == 0 && argc == 1) {
    filter_eq = true;
    ++v->store->filter_eq_hits;
    const unsigned char* txt = sqlite3_value_text(argv[0]);
    if (txt != nullptr) {
      wanted.assign(reinterpret_cast<const char*>(txt));
    }
  }
  for (const auto& entry : v->store->rows) {
    if (filter_eq && entry.second != wanted) {
      continue;
    }
    c->snapshot.push_back(entry);
  }
  return SQLITE_OK;
}

int TestVtabNext(sqlite3_vtab_cursor* pCursor) {
  auto* c = reinterpret_cast<CVtabCursorHandle*>(pCursor);
  ++c->pos;
  return SQLITE_OK;
}

int TestVtabEof(sqlite3_vtab_cursor* pCursor) {  // NOLINT(misc-const-correctness)
  const auto* c = reinterpret_cast<const CVtabCursorHandle*>(pCursor);
  return c->pos >= c->snapshot.size() ? 1 : 0;
}

int TestVtabColumn(sqlite3_vtab_cursor* pCursor,  // NOLINT(misc-const-correctness)
                   sqlite3_context* ctx, int iCol) {
  const auto* c = reinterpret_cast<const CVtabCursorHandle*>(pCursor);
  if (iCol == 0) {
    const std::string& label = c->snapshot[c->pos].second;
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    sqlite3_result_text(ctx, label.c_str(), static_cast<int>(label.size()), SQLITE_TRANSIENT);
  } else {
    sqlite3_result_null(ctx);
  }
  return SQLITE_OK;
}

int TestVtabRowid(sqlite3_vtab_cursor* pCursor,  // NOLINT(misc-const-correctness)
                  sqlite3_int64* pRowid) {
  const auto* c = reinterpret_cast<const CVtabCursorHandle*>(pCursor);
  *pRowid = c->snapshot[c->pos].first;
  return SQLITE_OK;
}

int TestVtabUpdate(sqlite3_vtab* pVTab,  // NOLINT(misc-const-correctness)
                   int argc,
                   sqlite3_value** argv,  // NOLINT(misc-const-correctness)
                   sqlite3_int64* pRowid) {
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  v->store->last_conflict_mode = sqlite3_vtab_on_conflict(v->db);
  if (argc == 1) {
    const sqlite3_int64 rid = sqlite3_value_int64(argv[0]);
    std::erase_if(v->store->rows, [rid](const auto& p) { return p.first == rid; });
    return SQLITE_OK;
  }
  const unsigned char* txt = sqlite3_value_text(argv[2]);
  const std::string label = txt != nullptr ? std::string{reinterpret_cast<const char*>(txt)} : "";
  if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
    const sqlite3_int64 rid = sqlite3_value_type(argv[1]) == SQLITE_NULL
                                  ? v->store->next_rowid++
                                  : sqlite3_value_int64(argv[1]);
    v->store->rows.emplace_back(rid, label);
    *pRowid = rid;
    return SQLITE_OK;
  }
  const sqlite3_int64 old_rid = sqlite3_value_int64(argv[0]);
  for (auto& entry : v->store->rows) {
    if (entry.first == old_rid) {
      entry.second = label;
      break;
    }
  }
  return SQLITE_OK;
}

int TestVtabBegin(sqlite3_vtab* pVTab) {  // NOLINT(misc-const-correctness)
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  v->store->backup = v->store->rows;
  return SQLITE_OK;
}

int TestVtabRollback(sqlite3_vtab* pVTab) {  // NOLINT(misc-const-correctness)
  const auto* v = reinterpret_cast<const CVtabHandle*>(pVTab);
  v->store->rows = v->store->backup;
  return SQLITE_OK;
}

void TestVtabModuleDestroy(void* pAux) {
  auto* store = static_cast<CVtabTestStore*>(pAux);
  ++store->module_destroyed;
}

}  // namespace c_api_test_support
