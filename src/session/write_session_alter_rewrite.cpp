#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "modern_sqlite/binder/bound_statement.hpp"
#include "modern_sqlite/syntax/ast.hpp"
#include "modern_sqlite/syntax/lexer.hpp"
#include "modern_sqlite/syntax/parser.hpp"
#include "modern_sqlite/text/text.hpp"
#include "write_session_alter_internal.hpp"
#include "write_session_triggers_internal.hpp"

namespace modern_sqlite::session_detail::alter_internal {

using trigger_internal::DequoteIdent;
using trigger_internal::QualifiedTargetSql;
using trigger_internal::QuoteIdent;
using trigger_internal::SliceSpan;

Error AlterError(ErrorCode code, std::string message) {
  return Error::Create(code, std::move(message));
}

Result<SyntaxTree> ParseAlterSql(Utf8View sql, std::string_view context) {
  auto parsed = ParseOne(sql);
  if (!parsed.has_value()) {
    return std::unexpected(AlterError(
        ErrorCode::Generic,
        std::string{context} + ": " + std::string{ParseErrorCodeName(parsed.error().code)}));
  }
  if (!parsed->tree.has_value()) {
    return std::unexpected(AlterError(ErrorCode::Generic, std::string{context} + ": empty SQL"));
  }
  return std::move(*parsed->tree);
}

bool HasSqliteInternalPrefix(std::string_view name) noexcept {
  constexpr std::string_view kPrefix = "sqlite_";
  if (name.size() < kPrefix.size()) {
    return false;
  }
  for (std::size_t i = 0U; i < kPrefix.size(); ++i) {
    char ch = name[i];
    if (ch >= 'A' && ch <= 'Z') {
      ch = static_cast<char>(ch - 'A' + 'a');
    }
    if (ch != kPrefix[i]) {
      return false;
    }
  }
  return true;
}

namespace {

[[nodiscard]] std::optional<std::string> TryDequote(const SyntaxTree& tree, SourceSpan span) {
  auto res = DequoteIdent(tree, span);
  if (!res.has_value()) {
    return std::nullopt;
  }
  return std::move(*res);
}

struct SpanReplacement {
  std::size_t begin = 0U;
  std::size_t end = 0U;
  std::string text{};
};

[[nodiscard]] bool NeedsSqlIdentifierQuoting(std::string_view name) {
  if (name.empty()) {
    return true;
  }
  Lexer lexer(Utf8View{name});
  const Token first = lexer.Next();
  const Token second = lexer.Next();
  return !(first.kind == TokenKind::Identifier && first.span.begin().value() == 0U &&
           first.span.end().value() == name.size() && second.kind == TokenKind::EndOfInput);
}

[[nodiscard]] std::string QuoteSingleString(std::string_view value) {
  std::string out;
  out.reserve(value.size() + 2U);
  out.push_back('\'');
  for (const char ch : value) {
    if (ch == '\'') {
      out.push_back('\'');
    }
    out.push_back(ch);
  }
  out.push_back('\'');
  return out;
}

// Formats an identifier replacement safely for splicing at `span` in `sql`:
// - Preserves token boundaries when replacing quoted tokens (which may lack adjacent whitespace).
// - Inserts a trailing space when emitting a double-quoted identifier immediately before '"'.
[[nodiscard]] std::string FormatReplacementForSpan(std::string_view sql, SourceSpan span,
                                                   std::string_view new_name, bool force_quote,
                                                   bool always_quote) {
  const std::size_t begin = span.begin().value();
  const std::size_t end = span.end().value();
  bool orig_quoted = false;
  if (begin < sql.size()) {
    const char first = sql[begin];
    orig_quoted = (first == '"' || first == '\'' || first == '`' || first == '[');
  }
  const bool emit_quoted =
      always_quote || force_quote || orig_quoted || NeedsSqlIdentifierQuoting(new_name);
  if (!emit_quoted) {
    return std::string{new_name};
  }
  std::string out = QuoteIdent(new_name);
  if (end < sql.size() && sql[end] == '"') {
    out.push_back(' ');
  }
  return out;
}

[[nodiscard]] Result<std::string> ApplySpanReplacements(std::string_view sql,
                                                        std::vector<SpanReplacement> replacements) {
  if (replacements.empty()) {
    return std::string{sql};
  }
  std::ranges::sort(replacements, [](const SpanReplacement& a, const SpanReplacement& b) {
    if (a.begin != b.begin) {
      return a.begin > b.begin;
    }
    return a.end > b.end;
  });
  std::vector<SpanReplacement> deduped;
  deduped.reserve(replacements.size());
  for (SpanReplacement& r : replacements) {
    if (!deduped.empty() && deduped.back().begin == r.begin && deduped.back().end == r.end) {
      continue;
    }
    if (!deduped.empty() && r.end > deduped.back().begin) {
      return std::unexpected(
          AlterError(ErrorCode::Internal, "overlapping SQL rewrite spans during ALTER TABLE"));
    }
    if (r.begin > r.end || r.end > sql.size()) {
      return std::unexpected(
          AlterError(ErrorCode::Internal, "out-of-range SQL rewrite span during ALTER TABLE"));
    }
    deduped.push_back(std::move(r));
  }
  std::string out{sql};
  for (const SpanReplacement& r : deduped) {
    out.replace(r.begin, r.end - r.begin, r.text);
  }
  return out;
}

[[nodiscard]] bool IsMainOrUnqualified(const SyntaxTree& tree, const QualifiedName& qname) {
  if (qname.parts.size() == 1U) {
    return true;
  }
  if (qname.parts.size() == 2U) {
    const auto schema = DequoteIdent(tree, qname.parts.front());
    return schema.has_value() && CatalogNamesEqual(*schema, "main");
  }
  return false;
}

[[nodiscard]] ExpressionId UnwrapParensAndCollate(const SyntaxTree& tree,
                                                  ExpressionId id) noexcept {
  while (true) {
    const Expression& expr = tree.expression(id);
    if (const auto* paren = std::get_if<ParenthesizedExpression>(&expr.payload); paren != nullptr) {
      id = paren->inner;
    } else if (const auto* coll = std::get_if<CollateExpression>(&expr.payload); coll != nullptr) {
      id = coll->operand;
    } else {
      return id;
    }
  }
}

// Extracts approximate output column names of a SelectStatement (for derived tables, CTEs, views).
[[nodiscard]] std::vector<std::string> ExtractSelectOutputNames(const SyntaxTree& tree,
                                                                const SelectStatement& select,
                                                                const CatalogSnapshot& catalog,
                                                                std::size_t depth = 0U);

[[nodiscard]] std::vector<std::string> ExtractTableSourceColumns(const SyntaxTree& tree,
                                                                 const TableSource& src,
                                                                 const CatalogSnapshot& catalog,
                                                                 std::size_t depth) {
  std::vector<std::string> cols;
  if (depth > 8U) {
    return cols;
  }
  if (src.subquery.has_value()) {
    return ExtractSelectOutputNames(tree, tree.select_query(*src.subquery), catalog, depth + 1U);
  }
  if (src.name.parts.empty()) {
    return cols;
  }
  const auto tname = TryDequote(tree, src.name.parts.back());
  if (!tname.has_value()) {
    return cols;
  }
  if (const auto tid = catalog.FindTable(*tname); tid.has_value()) {
    for (const CatalogColumn& c : catalog.table(*tid).columns) {
      cols.push_back(c.name);
    }
    return cols;
  }
  if (const auto vid = catalog.FindView(*tname); vid.has_value()) {
    const CatalogView& view = catalog.view(*vid);
    if (!view.column_names.empty()) {
      return view.column_names;
    }
    const SyntaxTree& vtree = catalog.definition(view.definition);
    if (const auto* cv = std::get_if<CreateViewStatement>(&vtree.statement()); cv != nullptr) {
      return ExtractSelectOutputNames(vtree, vtree.select_query(cv->query), catalog, depth + 1U);
    }
  }
  return cols;
}

[[nodiscard]] std::vector<std::string> ExtractSelectOutputNames(const SyntaxTree& tree,
                                                                const SelectStatement& select,
                                                                const CatalogSnapshot& catalog,
                                                                std::size_t depth) {
  std::vector<std::string> names;
  if (depth > 8U) {
    return names;
  }
  const auto* core = std::get_if<SelectCore>(&select.first);
  if (core == nullptr) {
    return names;
  }
  for (const ResultColumn& rc : core->result_columns) {
    if (rc.alias.has_value()) {
      if (const auto a = TryDequote(tree, *rc.alias); a.has_value()) {
        names.push_back(*a);
      }
      continue;
    }
    const Expression& expr = tree.expression(UnwrapParensAndCollate(tree, rc.expression));
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload);
        ident != nullptr && !ident->name.parts.empty()) {
      if (const auto cname = TryDequote(tree, ident->name.parts.back()); cname.has_value()) {
        names.push_back(*cname);
      }
      continue;
    }
    if (const auto* wild = std::get_if<WildcardExpression>(&expr.payload); wild != nullptr) {
      for (const TableSource& src : core->from) {
        if (wild->qualifier.has_value() && !wild->qualifier->parts.empty()) {
          const auto q = TryDequote(tree, wild->qualifier->parts.back());
          const std::optional<std::string> src_label =
              src.alias.has_value()
                  ? TryDequote(tree, *src.alias)
                  : (!src.name.parts.empty() ? TryDequote(tree, src.name.parts.back())
                                             : std::nullopt);
          if (!q.has_value() || !src_label.has_value() || !CatalogNamesEqual(*q, *src_label)) {
            continue;
          }
        }
        std::vector<std::string> src_cols =
            ExtractTableSourceColumns(tree, src, catalog, depth + 1U);
        names.insert(names.end(), src_cols.begin(), src_cols.end());
      }
    }
  }
  return names;
}

[[nodiscard]] bool TableHasColumn(const CatalogSnapshot& catalog, TableId tid,
                                  std::string_view col_name) noexcept {
  return catalog.FindColumn(tid, col_name).has_value();
}

// ============================================================================
// Double-Quoted String Literal Fixer (SQLite renameFixQuotes parity)
// ============================================================================

[[nodiscard]] bool SourceListHasColumn(const SyntaxTree& tree, std::span<const TableSource> sources,
                                       const CatalogSnapshot& catalog,
                                       std::span<const std::string> cte_names,
                                       std::string_view col_name) {
  for (const TableSource& src : sources) {
    if (src.subquery.has_value()) {
      const auto cols =
          ExtractSelectOutputNames(tree, tree.select_query(*src.subquery), catalog, 0U);
      for (const std::string& c : cols) {
        if (CatalogNamesEqual(c, col_name)) {
          return true;
        }
      }
      continue;
    }
    if (src.name.parts.empty()) {
      continue;
    }
    const auto tname = TryDequote(tree, src.name.parts.back());
    if (!tname.has_value()) {
      continue;
    }
    const bool is_cte =
        src.name.parts.size() == 1U && std::ranges::any_of(cte_names, [&](const std::string& c) {
          return CatalogNamesEqual(c, *tname);
        });
    if (is_cte) {
      return true;  // Conservatively preserve identifiers when CTE columns might match.
    }
    if (const auto tid = catalog.FindTable(*tname);
        tid.has_value() && TableHasColumn(catalog, *tid, col_name)) {
      return true;
    }
    if (const auto vid = catalog.FindView(*tname); vid.has_value()) {
      const auto cols = ExtractTableSourceColumns(tree, src, catalog, 0U);
      for (const std::string& c : cols) {
        if (CatalogNamesEqual(c, col_name)) {
          return true;
        }
      }
    }
  }
  return false;
}

[[nodiscard]] bool IsRowIdAliasText(std::string_view name) noexcept {
  return CatalogNamesEqual(name, "rowid") || CatalogNamesEqual(name, "_rowid_") ||
         CatalogNamesEqual(name, "oid");
}

[[nodiscard]] Status FixSchemaDoubleQuotedStringsImpl(
    std::vector<SchemaRow>& rows, const CatalogSnapshotPtr& catalog,
    const SessionRegistrationSnapshot* registrations) {
  const BindOptions strict_opts{.enable_double_quoted_strings = false};
  const BindOptions dqs_opts{.enable_double_quoted_strings = true};

  for (SchemaRow& row : rows) {
    if (HasSqliteInternalPrefix(row.name) || !row.sql.has_value() ||
        row.sql->find('"') == std::string::npos) {
      continue;
    }
    auto parsed = ParseAlterSql(Utf8View{*row.sql}, "error in " + row.type + " " + row.name);
    if (!parsed.has_value()) {
      continue;
    }
    const SyntaxTree& tree = *parsed;
    std::vector<SpanReplacement> repls;

    const auto maybe_fix_dqs_expr = [&](ExpressionId root, const auto& is_known_column) {
      std::vector<ExpressionId> stack{root};
      while (!stack.empty()) {
        const ExpressionId id = stack.back();
        stack.pop_back();
        const Expression& expr = tree.expression(id);
        if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload);
            ident != nullptr && ident->name.parts.size() == 1U) {
          const SourceSpan span = ident->name.parts.front();
          const std::string_view raw = SliceSpan(tree, span);
          if (!raw.empty() && raw.front() == '"') {
            if (const auto decoded = TryDequote(tree, span);
                decoded.has_value() && !is_known_column(*decoded)) {
              repls.push_back(SpanReplacement{
                  .begin = span.begin().value(),
                  .end = span.end().value(),
                  .text = QuoteSingleString(*decoded),
              });
            }
          }
          continue;
        }
        if (std::holds_alternative<SubqueryExpression>(expr.payload)) {
          continue;
        }
        ForEachDirectExpressionChild(expr, [&](ExpressionId child) { stack.push_back(child); });
      }
    };

    if (const auto* create_tbl = std::get_if<CreateTableStatement>(&tree.statement());
        create_tbl != nullptr) {
      std::vector<std::string> col_names;
      col_names.reserve(create_tbl->columns.size());
      for (const ColumnDefinition& col : create_tbl->columns) {
        if (const auto n = TryDequote(tree, col.name); n.has_value()) {
          col_names.push_back(*n);
        }
      }
      const auto has_col = [&](std::string_view name, bool allow_rowid) {
        if (allow_rowid && !create_tbl->without_rowid && IsRowIdAliasText(name)) {
          return true;
        }
        return std::ranges::any_of(
            col_names, [&](const std::string& c) { return CatalogNamesEqual(c, name); });
      };
      for (const ColumnDefinition& col : create_tbl->columns) {
        for (const ColumnConstraint& c : col.constraints) {
          if (const auto* ck = std::get_if<CheckColumnConstraint>(&c.payload); ck != nullptr) {
            maybe_fix_dqs_expr(ck->expression,
                               [&](std::string_view n) { return has_col(n, true); });
          } else if (const auto* gen = std::get_if<GeneratedColumnConstraint>(&c.payload);
                     gen != nullptr) {
            maybe_fix_dqs_expr(gen->expression,
                               [&](std::string_view n) { return has_col(n, false); });
          }
        }
      }
      for (const TableConstraint& tc : create_tbl->constraints) {
        if (const auto* ck = std::get_if<CheckTableConstraint>(&tc.payload); ck != nullptr) {
          maybe_fix_dqs_expr(ck->expression, [&](std::string_view n) { return has_col(n, true); });
        }
      }
    } else if (const auto* create_idx = std::get_if<CreateIndexStatement>(&tree.statement());
               create_idx != nullptr) {
      const auto tid = catalog->FindTable(row.tbl_name);
      if (tid.has_value()) {
        const CatalogTable& tbl = catalog->table(*tid);
        const auto has_col = [&](std::string_view name) {
          if (!tbl.without_rowid && IsRowIdAliasText(name)) {
            return true;
          }
          return catalog->FindColumn(*tid, name).has_value();
        };
        for (const IndexedTerm& term : create_idx->terms) {
          maybe_fix_dqs_expr(term.expression, has_col);
        }
        if (create_idx->where.has_value()) {
          maybe_fix_dqs_expr(*create_idx->where, has_col);
        }
      }
    } else if (const auto* create_view = std::get_if<CreateViewStatement>(&tree.statement());
               create_view != nullptr) {
      // Fast path: only rewrite view DQS literals if strict bind fails while DQS bind succeeds.
      const std::string probe_sql =
          "SELECT * FROM " + QualifiedTargetSql(*catalog, row.name) + " LIMIT 0";
      auto p1 = ParseAlterSql(Utf8View{probe_sql}, "view probe");
      auto p2 = ParseAlterSql(Utf8View{probe_sql}, "view probe");
      if (p1.has_value() && p2.has_value()) {
        const auto strict_b = BindStatement(std::move(*p1), catalog, BindEnvOrCore(registrations),
                                            strict_opts, nullptr);
        const auto dqs_b =
            BindStatement(std::move(*p2), catalog, BindEnvOrCore(registrations), dqs_opts, nullptr);
        if (!strict_b.has_value() && dqs_b.has_value()) {
          auto walk_view_select = [&](auto&& self, const SelectStatement& sel,
                                      std::vector<std::string> cte_names) -> void {
            if (sel.with_clause.has_value()) {
              for (const CommonTableExpression& cte : sel.with_clause->expressions) {
                if (const auto n = TryDequote(tree, cte.name); n.has_value()) {
                  cte_names.push_back(*n);
                }
              }
              for (const CommonTableExpression& cte : sel.with_clause->expressions) {
                self(self, tree.select_query(cte.query), cte_names);
              }
            }
            const auto walk_core = [&](const QueryCore& qcore) {
              if (const auto* sc = std::get_if<SelectCore>(&qcore); sc != nullptr) {
                for (const TableSource& src : sc->from) {
                  if (src.subquery.has_value()) {
                    self(self, tree.select_query(*src.subquery), cte_names);
                  }
                }
                const auto is_col = [&](std::string_view name) {
                  if (IsRowIdAliasText(name)) {
                    return true;
                  }
                  return SourceListHasColumn(tree, sc->from, *catalog, cte_names, name);
                };
                for (const TableSource& src : sc->from) {
                  if (src.on.has_value()) {
                    maybe_fix_dqs_expr(*src.on, is_col);
                  }
                }
                for (const ResultColumn& rc : sc->result_columns) {
                  maybe_fix_dqs_expr(rc.expression, is_col);
                }
                if (sc->where.has_value()) {
                  maybe_fix_dqs_expr(*sc->where, is_col);
                }
                for (const ExpressionId g : sc->group_by) {
                  maybe_fix_dqs_expr(g, is_col);
                }
                if (sc->having.has_value()) {
                  maybe_fix_dqs_expr(*sc->having, is_col);
                }
              }
            };
            walk_core(sel.first);
            for (const CompoundTerm& ct : sel.compounds) {
              walk_core(ct.core);
            }
          };
          walk_view_select(walk_view_select, tree.select_query(create_view->query), {});
        }
      }
    }

    if (!repls.empty()) {
      auto fixed = ApplySpanReplacements(tree.source().bytes(), std::move(repls));
      if (!fixed.has_value()) {
        return std::unexpected(std::move(fixed.error()));
      }
      row.sql = std::move(*fixed);
      row.modified = true;
    }
  }
  return {};
}

// ============================================================================
// AST Rewriter for ALTER TABLE RENAME TO
// ============================================================================

struct RenameTableScope {
  std::vector<std::string> cte_names{};
  bool unaliased_target_visible = false;
  bool shadowed_by_other_alias = false;
  bool new_old_pseudo_active = false;
  bool excluded_pseudo_active = false;
  const RenameTableScope* parent = nullptr;

  [[nodiscard]] bool IsCteName(std::string_view name) const noexcept {
    for (const RenameTableScope* cur = this; cur != nullptr; cur = cur->parent) {
      for (const std::string& cte : cur->cte_names) {
        if (CatalogNamesEqual(cte, name)) {
          return true;
        }
      }
    }
    return false;
  }

  [[nodiscard]] bool IsNewOldPseudoActive() const noexcept {
    for (const RenameTableScope* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->new_old_pseudo_active) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool IsExcludedPseudoActive() const noexcept {
    for (const RenameTableScope* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->excluded_pseudo_active) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool ShouldRewriteQualifier(std::string_view old_table) const noexcept {
    if (IsExcludedPseudoActive() && CatalogNamesEqual(old_table, "excluded")) {
      return false;
    }
    if (IsNewOldPseudoActive() &&
        (CatalogNamesEqual(old_table, "new") || CatalogNamesEqual(old_table, "old"))) {
      return false;
    }
    for (const RenameTableScope* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->shadowed_by_other_alias) {
        return false;
      }
      if (cur->unaliased_target_visible) {
        return true;
      }
    }
    return false;
  }
};

class RenameTableRewriter {
 public:
  RenameTableRewriter(const SyntaxTree& tree, const RenameTableSpec& spec)
      : tree_(tree),
        old_table_(spec.old_table),
        new_table_(spec.new_table),
        force_quote_(spec.force_quote_new) {}

  [[nodiscard]] Result<std::vector<SpanReplacement>> Rewrite(const SchemaRow& row) {
    const std::string_view row_type = row.type;
    const std::string_view row_name = row.name;
    const std::string_view row_tbl_name = row.tbl_name;
    const Statement& stmt = tree_.statement();
    if (const auto* create_tbl = std::get_if<CreateTableStatement>(&stmt); create_tbl != nullptr) {
      if (CatalogNamesEqual(row_name, old_table_) && !create_tbl->name.parts.empty()) {
        AddReplacement(create_tbl->name.parts.back());
      }
      for (const ColumnDefinition& col : create_tbl->columns) {
        for (const ColumnConstraint& c : col.constraints) {
          if (const auto* fk = std::get_if<ForeignKeyColumnConstraint>(&c.payload); fk != nullptr) {
            MaybeReplaceTableSpan(fk->clause.parent_table);
          }
        }
      }
      for (const TableConstraint& tc : create_tbl->constraints) {
        if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&tc.payload); fk != nullptr) {
          MaybeReplaceTableSpan(fk->clause.parent_table);
        }
      }
      return std::move(replacements_);
    }

    if (const auto* create_idx = std::get_if<CreateIndexStatement>(&stmt); create_idx != nullptr) {
      if (CatalogNamesEqual(row_tbl_name, old_table_) && !create_idx->table.parts.empty()) {
        AddReplacement(create_idx->table.parts.back());
        RenameTableScope scope;
        scope.unaliased_target_visible = true;
        for (const IndexedTerm& term : create_idx->terms) {
          WalkExpression(term.expression, scope);
        }
        if (create_idx->where.has_value()) {
          WalkExpression(*create_idx->where, scope);
        }
      }
      return std::move(replacements_);
    }

    if (const auto* create_view = std::get_if<CreateViewStatement>(&stmt); create_view != nullptr) {
      if (CatalogNamesEqual(row_type, "view")) {
        const RenameTableScope root_scope;
        WalkSelect(tree_.select_query(create_view->query), root_scope);
      }
      return std::move(replacements_);
    }

    if (const auto* create_trig = std::get_if<CreateTriggerStatement>(&stmt);
        create_trig != nullptr) {
      if (CatalogNamesEqual(row_tbl_name, old_table_) && !create_trig->target.parts.empty()) {
        AddReplacement(create_trig->target.parts.back());
      }
      RenameTableScope root_scope;
      root_scope.new_old_pseudo_active = true;
      if (create_trig->when.has_value()) {
        WalkExpression(*create_trig->when, root_scope);
      }
      for (const TriggerBodyStatement& body_stmt : create_trig->body) {
        if (const auto* qid = std::get_if<SelectQueryId>(&body_stmt); qid != nullptr) {
          WalkSelect(tree_.select_query(*qid), root_scope);
        } else if (const auto* ins = std::get_if<InsertStatement>(&body_stmt); ins != nullptr) {
          WalkInsert(*ins, root_scope);
        } else if (const auto* upd = std::get_if<UpdateStatement>(&body_stmt); upd != nullptr) {
          WalkUpdate(*upd, root_scope);
        } else if (const auto* del = std::get_if<DeleteStatement>(&body_stmt); del != nullptr) {
          WalkDelete(*del, root_scope);
        }
      }
      return std::move(replacements_);
    }

    return std::move(replacements_);
  }

 private:
  void AddReplacement(SourceSpan span) {
    // SQLite's renameTableFunc always double-quotes renamed table identifiers cleanly (safe at all
    // token boundaries, including CREATE TABLE"t" or FROM t"alias").
    replacements_.push_back(SpanReplacement{
        .begin = span.begin().value(),
        .end = span.end().value(),
        .text =
            FormatReplacementForSpan(tree_.source().bytes(), span, new_table_, force_quote_, true),
    });
  }

  void MaybeReplaceTableSpan(SourceSpan span) {
    const auto decoded = TryDequote(tree_, span);
    if (decoded.has_value() && CatalogNamesEqual(*decoded, old_table_)) {
      AddReplacement(span);
    }
  }

  void WalkWithClause(const std::optional<WithClause>& with_clause, RenameTableScope& scope) {
    if (!with_clause.has_value()) {
      return;
    }
    // In SQLite, RECURSIVE is optional and all sibling CTEs in WITH are visible to each other.
    for (const CommonTableExpression& cte : with_clause->expressions) {
      if (const auto n = TryDequote(tree_, cte.name); n.has_value()) {
        scope.cte_names.push_back(*n);
      }
    }
    for (const CommonTableExpression& cte : with_clause->expressions) {
      WalkSelect(tree_.select_query(cte.query), scope);
    }
  }

  void WalkSelect(const SelectStatement& select, const RenameTableScope& parent_scope) {
    RenameTableScope with_scope;
    with_scope.parent = &parent_scope;
    WalkWithClause(select.with_clause, with_scope);
    WalkQueryCore(select.first, with_scope);
    for (const CompoundTerm& term : select.compounds) {
      WalkQueryCore(term.core, with_scope);
    }
    RenameTableScope tail_scope;
    tail_scope.parent = &with_scope;
    if (const auto* core = std::get_if<SelectCore>(&select.first); core != nullptr) {
      CollectFromScope(core->from, with_scope, tail_scope, false);
    }
    for (const OrderingTerm& ord : select.order_by) {
      WalkExpression(ord.expression, tail_scope);
    }
    if (select.limit.has_value()) {
      WalkExpression(select.limit->limit, tail_scope);
      if (select.limit->offset.has_value()) {
        WalkExpression(*select.limit->offset, tail_scope);
      }
    }
  }

  void CollectFromScope(std::span<const TableSource> sources, const RenameTableScope& lookup_scope,
                        RenameTableScope& out_scope, bool rewrite_table_names) {
    for (const TableSource& src : sources) {
      if (src.subquery.has_value()) {
        if (rewrite_table_names) {
          WalkSelect(tree_.select_query(*src.subquery), lookup_scope);
        }
        if (src.alias.has_value()) {
          if (const auto a = TryDequote(tree_, *src.alias);
              a.has_value() && CatalogNamesEqual(*a, old_table_)) {
            out_scope.shadowed_by_other_alias = true;
          }
        }
        continue;
      }
      if (!src.name.parts.empty()) {
        const auto tname = TryDequote(tree_, src.name.parts.back());
        const bool is_cte =
            src.name.parts.size() == 1U && tname.has_value() && lookup_scope.IsCteName(*tname);
        const bool is_target = !is_cte && IsMainOrUnqualified(tree_, src.name) &&
                               tname.has_value() && CatalogNamesEqual(*tname, old_table_);
        if (is_target) {
          if (rewrite_table_names) {
            AddReplacement(src.name.parts.back());
          }
          if (!src.alias.has_value()) {
            out_scope.unaliased_target_visible = true;
          } else if (const auto a = TryDequote(tree_, *src.alias);
                     a.has_value() && CatalogNamesEqual(*a, old_table_)) {
            // Explicit self-alias `FROM t AS t` shadows any outer unaliased `t`!
            out_scope.shadowed_by_other_alias = true;
          }
        } else {
          if (src.alias.has_value()) {
            if (const auto a = TryDequote(tree_, *src.alias);
                a.has_value() && CatalogNamesEqual(*a, old_table_)) {
              out_scope.shadowed_by_other_alias = true;
            }
          } else if (tname.has_value() && CatalogNamesEqual(*tname, old_table_)) {
            out_scope.shadowed_by_other_alias = true;
          }
        }
      }
    }
  }

  void WalkQueryCore(const QueryCore& core, const RenameTableScope& parent_scope) {
    if (const auto* vals = std::get_if<ValuesCore>(&core); vals != nullptr) {
      for (const auto& row : vals->rows) {
        for (const ExpressionId eid : row) {
          WalkExpression(eid, parent_scope);
        }
      }
      return;
    }
    const auto& sel = std::get<SelectCore>(core);
    RenameTableScope core_scope;
    core_scope.parent = &parent_scope;
    CollectFromScope(sel.from, parent_scope, core_scope, true);
    for (const TableSource& src : sel.from) {
      if (src.on.has_value()) {
        WalkExpression(*src.on, core_scope);
      }
    }
    for (const ResultColumn& rc : sel.result_columns) {
      WalkExpression(rc.expression, core_scope);
    }
    if (sel.where.has_value()) {
      WalkExpression(*sel.where, core_scope);
    }
    for (const ExpressionId g : sel.group_by) {
      WalkExpression(g, core_scope);
    }
    if (sel.having.has_value()) {
      WalkExpression(*sel.having, core_scope);
    }
    for (const NamedWindowDefinition& win : sel.windows) {
      WalkWindowSpec(win.specification, core_scope);
    }
  }

  void WalkInsert(const InsertStatement& ins, const RenameTableScope& parent_scope) {
    RenameTableScope scope;
    scope.parent = &parent_scope;
    WalkWithClause(ins.with_clause, scope);
    const auto tname =
        !ins.table.parts.empty() ? TryDequote(tree_, ins.table.parts.back()) : std::nullopt;
    const bool is_target = IsMainOrUnqualified(tree_, ins.table) && tname.has_value() &&
                           CatalogNamesEqual(*tname, old_table_);
    if (is_target) {
      AddReplacement(ins.table.parts.back());
    }
    if (const auto* vals = std::get_if<InsertValuesSource>(&ins.source); vals != nullptr) {
      for (const ExpressionId eid : vals->values) {
        WalkExpression(eid, scope);
      }
    } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins.source); sel != nullptr) {
      WalkSelect(tree_.select_query(sel->query), scope);
    }
    RenameTableScope target_scope;
    target_scope.parent = &scope;
    if (is_target && !ins.alias.has_value()) {
      target_scope.unaliased_target_visible = true;
    } else if (ins.alias.has_value()) {
      if (const auto a = TryDequote(tree_, *ins.alias);
          a.has_value() && CatalogNamesEqual(*a, old_table_)) {
        target_scope.shadowed_by_other_alias = true;
      }
    }
    RenameTableScope upsert_scope = target_scope;
    upsert_scope.excluded_pseudo_active = true;
    for (const UpsertClause& u : ins.upserts) {
      for (const IndexedTerm& term : u.conflict_target) {
        WalkExpression(term.expression, target_scope);
      }
      if (const std::optional<ExpressionId> target_where = u.target_where;
          target_where.has_value()) {
        WalkExpression(*target_where, target_scope);
      }
      for (const UpdateAssignment& a : u.update_assignments) {
        if (!a.tuple_expressions.empty()) {
          for (const ExpressionId eid : a.tuple_expressions) {
            WalkExpression(eid, upsert_scope);
          }
        } else {
          WalkExpression(a.expression, upsert_scope);
        }
      }
      if (const std::optional<ExpressionId> update_where = u.update_where;
          update_where.has_value()) {
        WalkExpression(*update_where, upsert_scope);
      }
    }
    for (const ResultColumn& rc : ins.returning) {
      WalkExpression(rc.expression, target_scope);
    }
  }

  void WalkUpdate(const UpdateStatement& upd, const RenameTableScope& parent_scope) {
    RenameTableScope scope;
    scope.parent = &parent_scope;
    WalkWithClause(upd.with_clause, scope);
    const auto tname =
        !upd.table.parts.empty() ? TryDequote(tree_, upd.table.parts.back()) : std::nullopt;
    const bool is_target = IsMainOrUnqualified(tree_, upd.table) && tname.has_value() &&
                           CatalogNamesEqual(*tname, old_table_);
    if (is_target) {
      AddReplacement(upd.table.parts.back());
    }
    RenameTableScope target_scope;
    target_scope.parent = &scope;
    if (is_target && !upd.alias.has_value()) {
      target_scope.unaliased_target_visible = true;
    } else if (upd.alias.has_value()) {
      if (const auto a = TryDequote(tree_, *upd.alias);
          a.has_value() && CatalogNamesEqual(*a, old_table_)) {
        target_scope.shadowed_by_other_alias = true;
      }
    }
    if (!upd.from.empty()) {
      RenameTableScope from_scope;
      from_scope.parent = &scope;
      CollectFromScope(upd.from, scope, from_scope, true);
      CollectFromScope(upd.from, scope, target_scope, false);
      for (const TableSource& src : upd.from) {
        if (src.on.has_value()) {
          WalkExpression(*src.on, from_scope);
        }
      }
    }
    for (const UpdateAssignment& a : upd.assignments) {
      if (!a.tuple_expressions.empty()) {
        for (const ExpressionId eid : a.tuple_expressions) {
          WalkExpression(eid, target_scope);
        }
      } else {
        WalkExpression(a.expression, target_scope);
      }
    }
    if (upd.where.has_value()) {
      WalkExpression(*upd.where, target_scope);
    }
    for (const ResultColumn& rc : upd.returning) {
      WalkExpression(rc.expression, target_scope);
    }
  }

  void WalkDelete(const DeleteStatement& del, const RenameTableScope& parent_scope) {
    RenameTableScope scope;
    scope.parent = &parent_scope;
    WalkWithClause(del.with_clause, scope);
    const auto tname =
        !del.table.parts.empty() ? TryDequote(tree_, del.table.parts.back()) : std::nullopt;
    const bool is_target = IsMainOrUnqualified(tree_, del.table) && tname.has_value() &&
                           CatalogNamesEqual(*tname, old_table_);
    if (is_target) {
      AddReplacement(del.table.parts.back());
    }
    RenameTableScope target_scope;
    target_scope.parent = &scope;
    if (is_target && !del.alias.has_value()) {
      target_scope.unaliased_target_visible = true;
    } else if (del.alias.has_value()) {
      if (const auto a = TryDequote(tree_, *del.alias);
          a.has_value() && CatalogNamesEqual(*a, old_table_)) {
        target_scope.shadowed_by_other_alias = true;
      }
    }
    if (del.where.has_value()) {
      WalkExpression(*del.where, target_scope);
    }
    for (const ResultColumn& rc : del.returning) {
      WalkExpression(rc.expression, target_scope);
    }
  }

  void WalkWindowSpec(const WindowSpecification& spec, const RenameTableScope& scope) {
    for (const ExpressionId eid : spec.partition_by) {
      WalkExpression(eid, scope);
    }
    for (const OrderingTerm& ord : spec.order_by) {
      WalkExpression(ord.expression, scope);
    }
    if (spec.frame.has_value()) {
      if (spec.frame->start.offset.has_value()) {
        WalkExpression(*spec.frame->start.offset, scope);
      }
      if (spec.frame->end.offset.has_value()) {
        WalkExpression(*spec.frame->end.offset, scope);
      }
    }
  }

  void WalkExpression(ExpressionId root, const RenameTableScope& scope) {
    std::vector<ExpressionId> stack{root};
    while (!stack.empty()) {
      const ExpressionId id = stack.back();
      stack.pop_back();
      const Expression& expr = tree_.expression(id);
      if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
        if (ident->name.parts.size() >= 2U) {
          const std::size_t tbl_idx = ident->name.parts.size() - 2U;
          const bool schema_ok =
              ident->name.parts.size() == 2U || (ident->name.parts.size() == 3U && [&]() {
                const auto s = TryDequote(tree_, ident->name.parts[0]);
                return s.has_value() && CatalogNamesEqual(*s, "main");
              }());
          if (schema_ok && scope.ShouldRewriteQualifier(old_table_)) {
            MaybeReplaceTableSpan(ident->name.parts[tbl_idx]);
          }
        }
        continue;
      }
      if (const auto* wild = std::get_if<WildcardExpression>(&expr.payload); wild != nullptr) {
        if (wild->qualifier.has_value() && !wild->qualifier->parts.empty() &&
            IsMainOrUnqualified(tree_, *wild->qualifier) &&
            scope.ShouldRewriteQualifier(old_table_)) {
          MaybeReplaceTableSpan(wild->qualifier->parts.back());
        }
        continue;
      }
      if (const auto* sub = std::get_if<SubqueryExpression>(&expr.payload); sub != nullptr) {
        WalkSelect(tree_.select_query(sub->query), scope);
        continue;
      }
      if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
        if (fn->over.has_value()) {
          WalkWindowSpec(*fn->over, scope);
        }
      }
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { stack.push_back(child); });
    }
  }

  const SyntaxTree& tree_;
  std::string_view old_table_;
  std::string_view new_table_;
  bool force_quote_ = false;
  std::vector<SpanReplacement> replacements_{};
};

// ============================================================================
// AST Rewriter for ALTER TABLE RENAME COLUMN
// ============================================================================

struct CteInfo {
  std::string name{};
  std::vector<std::string> columns{};
};

struct RenameColScope {
  std::vector<CteInfo> ctes{};
  std::vector<std::string> target_qualifiers{};
  std::vector<std::string> other_qualifiers{};
  std::vector<std::string> other_qualifier_tables{};
  std::vector<std::string> result_aliases{};
  bool target_in_scope = false;
  bool other_has_old_col = false;
  bool natural_target_precedes_other = false;
  bool allow_new_old_trigger_rows = false;
  bool allow_excluded_qualifier = false;
  const RenameColScope* parent = nullptr;

  [[nodiscard]] const CteInfo* LookupCte(std::string_view name) const noexcept {
    for (const RenameColScope* cur = this; cur != nullptr; cur = cur->parent) {
      for (const CteInfo& cte : cur->ctes) {
        if (CatalogNamesEqual(cte.name, name)) {
          return &cte;
        }
      }
    }
    return nullptr;
  }

  [[nodiscard]] bool QualifierMapsToTarget(const CatalogSnapshot& catalog,
                                           const RenameColumnSpec& spec,
                                           std::string_view qual) const noexcept {
    // Check explicit table/alias qualifiers from innermost to outermost BEFORE trigger/UPSERT
    // pseudo-qualifiers so `FROM other AS new` shadows trigger `NEW.`.
    for (const RenameColScope* cur = this; cur != nullptr; cur = cur->parent) {
      bool in_target = false;
      bool in_other = false;
      for (const std::string& tq : cur->target_qualifiers) {
        if (CatalogNamesEqual(tq, qual)) {
          in_target = true;
          break;
        }
      }
      for (const std::string& oq : cur->other_qualifiers) {
        if (CatalogNamesEqual(oq, qual)) {
          in_other = true;
          break;
        }
      }
      if (in_target && in_other) {
        // Mixed join sharing same qualifier (e.g. FROM t JOIN other AS t): rewrite if target has
        // old_col and none of the other-aliased tables have it.
        bool other_has = false;
        for (const std::string& other_tbl : cur->other_qualifier_tables) {
          if (const auto otid = catalog.FindTable(other_tbl);
              otid.has_value() && TableHasColumn(catalog, *otid, spec.old_col)) {
            other_has = true;
            break;
          }
        }
        const auto ttid = catalog.FindTable(spec.target_table);
        return ttid.has_value() && TableHasColumn(catalog, *ttid, spec.old_col) && !other_has;
      }
      if (in_other) {
        return false;
      }
      if (in_target) {
        return true;
      }
      if (cur->allow_excluded_qualifier && CatalogNamesEqual(qual, "excluded")) {
        return true;
      }
      if (cur->allow_new_old_trigger_rows &&
          (CatalogNamesEqual(qual, "new") || CatalogNamesEqual(qual, "old"))) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool UnqualifiedResolvesToTarget() const noexcept {
    for (const RenameColScope* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->target_in_scope) {
        if (!cur->other_has_old_col) {
          return true;
        }
        return cur->natural_target_precedes_other;
      }
      if (cur->other_has_old_col) {
        return false;
      }
    }
    return false;
  }

  [[nodiscard]] bool MatchesResultAlias(std::string_view name) const noexcept {
    return std::ranges::any_of(
        result_aliases, [&](const std::string& alias) { return CatalogNamesEqual(alias, name); });
  }
};

class RenameColumnRewriter {
 public:
  RenameColumnRewriter(const SyntaxTree& tree, const CatalogSnapshot& catalog,
                       const RenameColumnSpec& spec)
      : tree_(tree),
        catalog_(catalog),
        spec_(spec),
        target_table_(spec.target_table),
        old_col_(spec.old_col),
        new_col_(spec.new_col),
        force_quote_(spec.force_quote_new) {}

  [[nodiscard]] Result<std::vector<SpanReplacement>> Rewrite(const SchemaRow& row) {
    const std::string_view row_type = row.type;
    const std::string_view row_name = row.name;
    const std::string_view row_tbl_name = row.tbl_name;
    const Statement& stmt = tree_.statement();
    if (const auto* create_tbl = std::get_if<CreateTableStatement>(&stmt); create_tbl != nullptr) {
      const bool is_target = CatalogNamesEqual(row_name, target_table_);
      if (is_target) {
        for (const ColumnDefinition& col : create_tbl->columns) {
          MaybeReplaceColSpan(col.name);
          for (const ColumnConstraint& c : col.constraints) {
            if (const auto* check = std::get_if<CheckColumnConstraint>(&c.payload);
                check != nullptr) {
              WalkSchemaColumnExpression(check->expression);
            } else if (const auto* gen = std::get_if<GeneratedColumnConstraint>(&c.payload);
                       gen != nullptr) {
              WalkSchemaColumnExpression(gen->expression);
            }
          }
        }
        for (const TableConstraint& tc : create_tbl->constraints) {
          if (const auto* pk = std::get_if<PrimaryKeyTableConstraint>(&tc.payload); pk != nullptr) {
            for (const IndexedTerm& term : pk->terms) {
              WalkIndexedTermExpression(term.expression);
            }
          } else if (const auto* uq = std::get_if<UniqueTableConstraint>(&tc.payload);
                     uq != nullptr) {
            for (const IndexedTerm& term : uq->terms) {
              WalkIndexedTermExpression(term.expression);
            }
          } else if (const auto* ck = std::get_if<CheckTableConstraint>(&tc.payload);
                     ck != nullptr) {
            WalkSchemaColumnExpression(ck->expression);
          } else if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&tc.payload);
                     fk != nullptr) {
            for (const SourceSpan col_span : fk->columns) {
              MaybeReplaceColSpan(col_span);
            }
          }
        }
      }
      // Rewrite parent column references in FOREIGN KEY clauses across ALL tables (including self).
      for (const ColumnDefinition& col : create_tbl->columns) {
        for (const ColumnConstraint& c : col.constraints) {
          if (const auto* fk = std::get_if<ForeignKeyColumnConstraint>(&c.payload); fk != nullptr) {
            RewriteForeignKeyParentColumns(fk->clause);
          }
        }
      }
      for (const TableConstraint& tc : create_tbl->constraints) {
        if (const auto* fk = std::get_if<ForeignKeyTableConstraint>(&tc.payload); fk != nullptr) {
          RewriteForeignKeyParentColumns(fk->clause);
        }
      }
      return std::move(replacements_);
    }

    if (const auto* create_idx = std::get_if<CreateIndexStatement>(&stmt); create_idx != nullptr) {
      if (CatalogNamesEqual(row_tbl_name, target_table_)) {
        for (const IndexedTerm& term : create_idx->terms) {
          WalkIndexedTermExpression(term.expression);
        }
        if (create_idx->where.has_value()) {
          WalkSchemaColumnExpression(*create_idx->where);
        }
      }
      return std::move(replacements_);
    }

    if (const auto* create_view = std::get_if<CreateViewStatement>(&stmt); create_view != nullptr) {
      if (CatalogNamesEqual(row_type, "view")) {
        const RenameColScope root_scope;
        WalkSelect(tree_.select_query(create_view->query), root_scope);
      }
      return std::move(replacements_);
    }

    if (const auto* create_trig = std::get_if<CreateTriggerStatement>(&stmt);
        create_trig != nullptr) {
      const bool on_target = CatalogNamesEqual(row_tbl_name, target_table_);
      if (on_target) {
        for (const SourceSpan col_span : create_trig->update_columns) {
          MaybeReplaceColSpan(col_span);
        }
      }
      RenameColScope trig_scope;
      trig_scope.allow_new_old_trigger_rows = on_target;
      if (create_trig->when.has_value()) {
        WalkExpression(*create_trig->when, trig_scope);
      }
      for (const TriggerBodyStatement& body_stmt : create_trig->body) {
        if (const auto* qid = std::get_if<SelectQueryId>(&body_stmt); qid != nullptr) {
          WalkSelect(tree_.select_query(*qid), trig_scope);
        } else if (const auto* ins = std::get_if<InsertStatement>(&body_stmt); ins != nullptr) {
          WalkInsert(*ins, trig_scope);
        } else if (const auto* upd = std::get_if<UpdateStatement>(&body_stmt); upd != nullptr) {
          WalkUpdate(*upd, trig_scope);
        } else if (const auto* del = std::get_if<DeleteStatement>(&body_stmt); del != nullptr) {
          WalkDelete(*del, trig_scope);
        }
      }
      return std::move(replacements_);
    }

    return std::move(replacements_);
  }

 private:
  void AddReplacement(SourceSpan span) {
    replacements_.push_back(SpanReplacement{
        .begin = span.begin().value(),
        .end = span.end().value(),
        .text =
            FormatReplacementForSpan(tree_.source().bytes(), span, new_col_, force_quote_, false),
    });
  }

  void MaybeReplaceColSpan(SourceSpan span) {
    const auto decoded = TryDequote(tree_, span);
    if (decoded.has_value() && CatalogNamesEqual(*decoded, old_col_)) {
      AddReplacement(span);
    }
  }

  void RewriteForeignKeyParentColumns(const ForeignKeyClause& fk) {
    const auto parent = TryDequote(tree_, fk.parent_table);
    if (!parent.has_value() || !CatalogNamesEqual(*parent, target_table_)) {
      return;
    }
    for (const SourceSpan col_span : fk.parent_columns) {
      MaybeReplaceColSpan(col_span);
    }
  }

  // Handles PK/UNIQUE/CREATE INDEX top-level IndexedTerm, supporting legacy single-quoted column
  // names (e.g. PRIMARY KEY('a'), CREATE INDEX i ON t('a')).
  void WalkIndexedTermExpression(ExpressionId root) {
    const ExpressionId unwrapped = UnwrapParensAndCollate(tree_, root);
    const Expression& expr = tree_.expression(unwrapped);
    if (const auto* lit = std::get_if<LiteralExpression>(&expr.payload);
        lit != nullptr && lit->kind == LiteralKind::String) {
      MaybeReplaceColSpan(lit->token);
      return;
    }
    WalkSchemaColumnExpression(root);
  }

  void WalkSchemaColumnExpression(ExpressionId root) {
    std::vector<ExpressionId> stack{root};
    while (!stack.empty()) {
      const ExpressionId id = stack.back();
      stack.pop_back();
      const Expression& expr = tree_.expression(id);
      if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
        if (ident->name.parts.size() == 1U) {
          MaybeReplaceColSpan(ident->name.parts.front());
        } else if (ident->name.parts.size() == 2U) {
          const auto qual = TryDequote(tree_, ident->name.parts[0]);
          if (qual.has_value() && CatalogNamesEqual(*qual, target_table_)) {
            MaybeReplaceColSpan(ident->name.parts[1]);
          }
        }
        continue;
      }
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { stack.push_back(child); });
    }
  }

  [[nodiscard]] bool SourceColumnsContainOld(std::span<const std::string> cols) const noexcept {
    return std::ranges::any_of(
        cols, [&](const std::string& c) { return CatalogNamesEqual(c, old_col_); });
  }

  void WalkWithClause(const std::optional<WithClause>& with_clause, RenameColScope& scope) {
    if (!with_clause.has_value()) {
      return;
    }
    // Always pre-register all sibling CTEs (RECURSIVE is optional in SQLite).
    for (const CommonTableExpression& cte : with_clause->expressions) {
      if (const auto n = TryDequote(tree_, cte.name); n.has_value()) {
        CteInfo info{.name = *n};
        if (!cte.columns.empty()) {
          for (const SourceSpan cs : cte.columns) {
            if (const auto cn = TryDequote(tree_, cs); cn.has_value()) {
              info.columns.push_back(*cn);
            }
          }
        } else {
          info.columns = ExtractSelectOutputNames(tree_, tree_.select_query(cte.query), catalog_);
        }
        scope.ctes.push_back(std::move(info));
      }
    }
    for (const CommonTableExpression& cte : with_clause->expressions) {
      WalkSelect(tree_.select_query(cte.query), scope);
    }
  }

  void CollectFromScope(std::span<const TableSource> sources, const RenameColScope& lookup_scope,
                        RenameColScope& out_scope, bool walk_subqueries) {
    bool seen_other_with_old_col = false;
    bool all_other_old_col_natural_after_target = true;
    for (const TableSource& src : sources) {
      if (src.subquery.has_value()) {
        if (walk_subqueries) {
          WalkSelect(tree_.select_query(*src.subquery), lookup_scope);
        }
        if (src.alias.has_value()) {
          if (const auto a = TryDequote(tree_, *src.alias); a.has_value()) {
            out_scope.other_qualifiers.push_back(*a);
          }
        }
        const auto sub_cols =
            ExtractSelectOutputNames(tree_, tree_.select_query(*src.subquery), catalog_);
        if (SourceColumnsContainOld(sub_cols)) {
          out_scope.other_has_old_col = true;
          if (!out_scope.target_in_scope || !src.natural) {
            all_other_old_col_natural_after_target = false;
          }
          seen_other_with_old_col = true;
        }
        continue;
      }
      if (src.name.parts.empty()) {
        continue;
      }
      const auto tname = TryDequote(tree_, src.name.parts.back());
      const CteInfo* cte = (src.name.parts.size() == 1U && tname.has_value())
                               ? lookup_scope.LookupCte(*tname)
                               : nullptr;
      const bool is_target = cte == nullptr && IsMainOrUnqualified(tree_, src.name) &&
                             tname.has_value() && CatalogNamesEqual(*tname, target_table_);
      const std::optional<std::string> alias =
          src.alias.has_value() ? TryDequote(tree_, *src.alias) : std::nullopt;
      if (is_target) {
        out_scope.target_in_scope = true;
        out_scope.target_qualifiers.push_back(alias.has_value() ? *alias : *tname);
      } else {
        if (alias.has_value()) {
          out_scope.other_qualifiers.push_back(*alias);
        } else if (tname.has_value()) {
          out_scope.other_qualifiers.push_back(*tname);
        }
        bool has_old = false;
        if (cte != nullptr) {
          has_old = SourceColumnsContainOld(cte->columns);
        } else if (tname.has_value()) {
          if (const auto otid = catalog_.FindTable(*tname);
              otid.has_value() && TableHasColumn(catalog_, *otid, old_col_)) {
            has_old = true;
            out_scope.other_qualifier_tables.push_back(*tname);
          } else if (catalog_.FindView(*tname).has_value()) {
            const auto vcols = ExtractTableSourceColumns(tree_, src, catalog_, 0U);
            has_old = SourceColumnsContainOld(vcols);
          }
        }
        if (has_old) {
          out_scope.other_has_old_col = true;
          if (!out_scope.target_in_scope || !src.natural) {
            all_other_old_col_natural_after_target = false;
          }
          seen_other_with_old_col = true;
        }
      }
    }
    if (out_scope.target_in_scope && seen_other_with_old_col &&
        all_other_old_col_natural_after_target) {
      out_scope.natural_target_precedes_other = true;
    }
    // Note: SQLite 3.54.0 NEVER rewrites JOIN ... USING(...) column lists (even on self-joins).
  }

  void WalkOrderByExpression(ExpressionId root, const RenameColScope& tail_scope) {
    const ExpressionId unwrapped = UnwrapParensAndCollate(tree_, root);
    const Expression& expr = tree_.expression(unwrapped);
    if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload);
        ident != nullptr && ident->name.parts.size() == 1U) {
      if (const auto name = TryDequote(tree_, ident->name.parts.front());
          name.has_value() && tail_scope.MatchesResultAlias(*name)) {
        // Explicit `AS alias` takes precedence over table column in ORDER BY.
        return;
      }
    }
    WalkExpression(root, tail_scope);
  }

  void WalkSelect(const SelectStatement& select, const RenameColScope& parent_scope) {
    RenameColScope with_scope;
    with_scope.parent = &parent_scope;
    with_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    with_scope.allow_excluded_qualifier = parent_scope.allow_excluded_qualifier;
    WalkWithClause(select.with_clause, with_scope);
    WalkQueryCore(select.first, with_scope);
    for (const CompoundTerm& term : select.compounds) {
      WalkQueryCore(term.core, with_scope);
    }
    RenameColScope tail_scope;
    tail_scope.parent = &with_scope;
    tail_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    tail_scope.allow_excluded_qualifier = parent_scope.allow_excluded_qualifier;
    if (const auto* core = std::get_if<SelectCore>(&select.first); core != nullptr) {
      CollectFromScope(core->from, with_scope, tail_scope, false);
      for (const ResultColumn& rc : core->result_columns) {
        if (rc.alias.has_value()) {
          if (const auto a = TryDequote(tree_, *rc.alias); a.has_value()) {
            tail_scope.result_aliases.push_back(*a);
          }
        }
      }
    }
    for (const OrderingTerm& ord : select.order_by) {
      WalkOrderByExpression(ord.expression, tail_scope);
    }
    if (select.limit.has_value()) {
      WalkExpression(select.limit->limit, tail_scope);
      if (select.limit->offset.has_value()) {
        WalkExpression(*select.limit->offset, tail_scope);
      }
    }
  }

  void WalkQueryCore(const QueryCore& core, const RenameColScope& parent_scope) {
    if (const auto* vals = std::get_if<ValuesCore>(&core); vals != nullptr) {
      for (const auto& row : vals->rows) {
        for (const ExpressionId eid : row) {
          WalkExpression(eid, parent_scope);
        }
      }
      return;
    }
    const auto& sel = std::get<SelectCore>(core);
    RenameColScope core_scope;
    core_scope.parent = &parent_scope;
    core_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    core_scope.allow_excluded_qualifier = parent_scope.allow_excluded_qualifier;
    CollectFromScope(sel.from, parent_scope, core_scope, true);
    for (const TableSource& src : sel.from) {
      if (src.on.has_value()) {
        WalkExpression(*src.on, core_scope);
      }
    }
    for (const ResultColumn& rc : sel.result_columns) {
      WalkExpression(rc.expression, core_scope);
    }
    if (sel.where.has_value()) {
      WalkExpression(*sel.where, core_scope);
    }
    for (const ExpressionId g : sel.group_by) {
      WalkExpression(g, core_scope);
    }
    if (sel.having.has_value()) {
      WalkExpression(*sel.having, core_scope);
    }
    for (const NamedWindowDefinition& win : sel.windows) {
      WalkWindowSpec(win.specification, core_scope);
    }
  }

  void WalkInsert(const InsertStatement& ins, const RenameColScope& parent_scope) {
    RenameColScope scope;
    scope.parent = &parent_scope;
    scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    WalkWithClause(ins.with_clause, scope);
    const auto tname =
        !ins.table.parts.empty() ? TryDequote(tree_, ins.table.parts.back()) : std::nullopt;
    const bool is_target = IsMainOrUnqualified(tree_, ins.table) && tname.has_value() &&
                           CatalogNamesEqual(*tname, target_table_);
    if (is_target) {
      for (const SourceSpan col_span : ins.columns) {
        MaybeReplaceColSpan(col_span);
      }
    }
    if (const auto* vals = std::get_if<InsertValuesSource>(&ins.source); vals != nullptr) {
      for (const ExpressionId eid : vals->values) {
        WalkExpression(eid, scope);
      }
    } else if (const auto* sel = std::get_if<InsertSelectSource>(&ins.source); sel != nullptr) {
      WalkSelect(tree_.select_query(sel->query), scope);
    }
    RenameColScope target_scope;
    target_scope.parent = &scope;
    target_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    if (is_target) {
      target_scope.target_in_scope = true;
      target_scope.allow_excluded_qualifier = true;
      if (ins.alias.has_value()) {
        if (const auto a = TryDequote(tree_, *ins.alias); a.has_value()) {
          target_scope.target_qualifiers.push_back(*a);
        }
      } else {
        target_scope.target_qualifiers.emplace_back(target_table_);
      }
    }
    for (const UpsertClause& u : ins.upserts) {
      for (const IndexedTerm& term : u.conflict_target) {
        WalkExpression(term.expression, target_scope);
      }
      if (const std::optional<ExpressionId> target_where = u.target_where;
          target_where.has_value()) {
        WalkExpression(*target_where, target_scope);
      }
      for (const UpdateAssignment& a : u.update_assignments) {
        if (is_target) {
          for (std::size_t ci = 0U; ci < a.column_count(); ++ci) {
            MaybeReplaceColSpan(a.column_span(ci));
          }
        }
        if (!a.tuple_expressions.empty()) {
          for (const ExpressionId eid : a.tuple_expressions) {
            WalkExpression(eid, target_scope);
          }
        } else {
          WalkExpression(a.expression, target_scope);
        }
      }
      if (const std::optional<ExpressionId> update_where = u.update_where;
          update_where.has_value()) {
        WalkExpression(*update_where, target_scope);
      }
    }
    for (const ResultColumn& rc : ins.returning) {
      WalkExpression(rc.expression, target_scope);
    }
  }

  void WalkUpdate(const UpdateStatement& upd, const RenameColScope& parent_scope) {
    RenameColScope scope;
    scope.parent = &parent_scope;
    scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    WalkWithClause(upd.with_clause, scope);
    const auto tname =
        !upd.table.parts.empty() ? TryDequote(tree_, upd.table.parts.back()) : std::nullopt;
    const bool is_target = IsMainOrUnqualified(tree_, upd.table) && tname.has_value() &&
                           CatalogNamesEqual(*tname, target_table_);
    RenameColScope target_scope;
    target_scope.parent = &scope;
    target_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    if (is_target) {
      target_scope.target_in_scope = true;
      if (upd.alias.has_value()) {
        if (const auto a = TryDequote(tree_, *upd.alias); a.has_value()) {
          target_scope.target_qualifiers.push_back(*a);
        }
      } else {
        target_scope.target_qualifiers.emplace_back(target_table_);
      }
    }
    if (!upd.from.empty()) {
      RenameColScope from_scope;
      from_scope.parent = &scope;
      from_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
      CollectFromScope(upd.from, scope, from_scope, true);
      CollectFromScope(upd.from, scope, target_scope, false);
      for (const TableSource& src : upd.from) {
        if (src.on.has_value()) {
          WalkExpression(*src.on, from_scope);
        }
      }
    }
    for (const UpdateAssignment& a : upd.assignments) {
      if (is_target) {
        for (std::size_t ci = 0U; ci < a.column_count(); ++ci) {
          MaybeReplaceColSpan(a.column_span(ci));
        }
      }
      if (!a.tuple_expressions.empty()) {
        for (const ExpressionId eid : a.tuple_expressions) {
          WalkExpression(eid, target_scope);
        }
      } else {
        WalkExpression(a.expression, target_scope);
      }
    }
    if (upd.where.has_value()) {
      WalkExpression(*upd.where, target_scope);
    }
    for (const ResultColumn& rc : upd.returning) {
      WalkExpression(rc.expression, target_scope);
    }
  }

  void WalkDelete(const DeleteStatement& del, const RenameColScope& parent_scope) {
    RenameColScope scope;
    scope.parent = &parent_scope;
    scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    WalkWithClause(del.with_clause, scope);
    const auto tname =
        !del.table.parts.empty() ? TryDequote(tree_, del.table.parts.back()) : std::nullopt;
    const bool is_target = IsMainOrUnqualified(tree_, del.table) && tname.has_value() &&
                           CatalogNamesEqual(*tname, target_table_);
    RenameColScope target_scope;
    target_scope.parent = &scope;
    target_scope.allow_new_old_trigger_rows = parent_scope.allow_new_old_trigger_rows;
    if (is_target) {
      target_scope.target_in_scope = true;
      if (del.alias.has_value()) {
        if (const auto a = TryDequote(tree_, *del.alias); a.has_value()) {
          target_scope.target_qualifiers.push_back(*a);
        }
      } else {
        target_scope.target_qualifiers.emplace_back(target_table_);
      }
    }
    if (del.where.has_value()) {
      WalkExpression(*del.where, target_scope);
    }
    for (const ResultColumn& rc : del.returning) {
      WalkExpression(rc.expression, target_scope);
    }
  }

  void WalkWindowSpec(const WindowSpecification& spec, const RenameColScope& scope) {
    for (const ExpressionId eid : spec.partition_by) {
      WalkExpression(eid, scope);
    }
    for (const OrderingTerm& ord : spec.order_by) {
      WalkExpression(ord.expression, scope);
    }
    if (spec.frame.has_value()) {
      if (spec.frame->start.offset.has_value()) {
        WalkExpression(*spec.frame->start.offset, scope);
      }
      if (spec.frame->end.offset.has_value()) {
        WalkExpression(*spec.frame->end.offset, scope);
      }
    }
  }

  void WalkExpression(ExpressionId root, const RenameColScope& scope) {
    std::vector<ExpressionId> stack{root};
    while (!stack.empty()) {
      const ExpressionId id = stack.back();
      stack.pop_back();
      const Expression& expr = tree_.expression(id);
      if (const auto* ident = std::get_if<IdentifierExpression>(&expr.payload); ident != nullptr) {
        if (ident->name.parts.size() == 1U) {
          if (scope.UnqualifiedResolvesToTarget()) {
            MaybeReplaceColSpan(ident->name.parts.front());
          }
        } else if (ident->name.parts.size() >= 2U) {
          const std::size_t qual_idx = ident->name.parts.size() - 2U;
          const bool schema_ok =
              ident->name.parts.size() == 2U || (ident->name.parts.size() == 3U && [&]() {
                const auto s = TryDequote(tree_, ident->name.parts[0]);
                return s.has_value() && CatalogNamesEqual(*s, "main");
              }());
          if (schema_ok) {
            const auto qual = TryDequote(tree_, ident->name.parts[qual_idx]);
            if (qual.has_value() && scope.QualifierMapsToTarget(catalog_, spec_, *qual)) {
              MaybeReplaceColSpan(ident->name.parts.back());
            }
          }
        }
        continue;
      }
      if (const auto* sub = std::get_if<SubqueryExpression>(&expr.payload); sub != nullptr) {
        WalkSelect(tree_.select_query(sub->query), scope);
        continue;
      }
      if (const auto* fn = std::get_if<FunctionCallExpression>(&expr.payload); fn != nullptr) {
        if (fn->over.has_value()) {
          WalkWindowSpec(*fn->over, scope);
        }
      }
      ForEachDirectExpressionChild(expr, [&](ExpressionId child) { stack.push_back(child); });
    }
  }

  const SyntaxTree& tree_;
  const CatalogSnapshot& catalog_;
  RenameColumnSpec spec_;
  std::string_view target_table_;
  std::string_view old_col_;
  std::string_view new_col_;
  bool force_quote_ = false;
  std::vector<SpanReplacement> replacements_{};
};

}  // namespace

Status FixSchemaDoubleQuotedStrings(std::vector<SchemaRow>& rows, const CatalogSnapshotPtr& catalog,
                                    const SessionRegistrationSnapshot* registrations) {
  return FixSchemaDoubleQuotedStringsImpl(rows, catalog, registrations);
}

Result<std::optional<std::string>> RewriteSqlForRenameTable(const SchemaRow& row,
                                                            const RenameTableSpec& spec) {
  if (!row.sql.has_value()) {
    return std::optional<std::string>{};
  }
  auto parsed = ParseAlterSql(Utf8View{*row.sql}, "error in " + row.type + " " + row.name);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  RenameTableRewriter rewriter(*parsed, spec);
  auto repls = rewriter.Rewrite(row);
  if (!repls.has_value()) {
    return std::unexpected(std::move(repls.error()));
  }
  if (repls->empty()) {
    return std::optional<std::string>{};
  }
  auto updated = ApplySpanReplacements(*row.sql, std::move(*repls));
  if (!updated.has_value()) {
    return std::unexpected(std::move(updated.error()));
  }
  return std::optional<std::string>{std::move(*updated)};
}

Result<std::optional<std::string>> RewriteSqlForRenameColumn(const SchemaRow& row,
                                                             const CatalogSnapshot& catalog,
                                                             const RenameColumnSpec& spec) {
  if (!row.sql.has_value()) {
    return std::optional<std::string>{};
  }
  auto parsed = ParseAlterSql(Utf8View{*row.sql}, "error in " + row.type + " " + row.name);
  if (!parsed.has_value()) {
    return std::unexpected(std::move(parsed.error()));
  }
  RenameColumnRewriter rewriter(*parsed, catalog, spec);
  auto repls = rewriter.Rewrite(row);
  if (!repls.has_value()) {
    return std::unexpected(std::move(repls.error()));
  }
  if (repls->empty()) {
    return std::optional<std::string>{};
  }
  auto updated = ApplySpanReplacements(*row.sql, std::move(*repls));
  if (!updated.has_value()) {
    return std::unexpected(std::move(updated.error()));
  }
  return std::optional<std::string>{std::move(*updated)};
}

}  // namespace modern_sqlite::session_detail::alter_internal
