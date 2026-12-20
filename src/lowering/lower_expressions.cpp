#include "../binder/constant_expression.hpp"
#include "modern_sqlite/base/compiler_continuation.hpp"
#include "modern_sqlite/runtime/function_registry.hpp"
#include "native_truth.hpp"
#include "plan_lowerer_internal.hpp"

namespace modern_sqlite::lowering_detail {

namespace {

[[nodiscard]] UnaryOperation ToUnaryOperation(BoundUnaryOperation operation) noexcept {
  switch (operation) {
    case BoundUnaryOperation::Negative:
      return UnaryOperation::Negate;
    case BoundUnaryOperation::BitwiseNot:
      return UnaryOperation::BitwiseNot;
    case BoundUnaryOperation::LogicalNot:
      return UnaryOperation::LogicalNot;
    case BoundUnaryOperation::Positive:
      break;
  }
  return UnaryOperation::Negate;
}

[[nodiscard]] BinaryOperation ToBinaryOperation(BoundBinaryOperation operation) noexcept {
  switch (operation) {
    case BoundBinaryOperation::Add:
      return BinaryOperation::Add;
    case BoundBinaryOperation::Subtract:
      return BinaryOperation::Subtract;
    case BoundBinaryOperation::Multiply:
      return BinaryOperation::Multiply;
    case BoundBinaryOperation::Divide:
      return BinaryOperation::Divide;
    case BoundBinaryOperation::Remainder:
      return BinaryOperation::Remainder;
    case BoundBinaryOperation::ShiftLeft:
      return BinaryOperation::ShiftLeft;
    case BoundBinaryOperation::ShiftRight:
      return BinaryOperation::ShiftRight;
    case BoundBinaryOperation::BitwiseAnd:
      return BinaryOperation::BitwiseAnd;
    case BoundBinaryOperation::BitwiseOr:
      return BinaryOperation::BitwiseOr;
    case BoundBinaryOperation::Concatenate:
      return BinaryOperation::Concatenate;
    case BoundBinaryOperation::LogicalAnd:
      return BinaryOperation::LogicalAnd;
    case BoundBinaryOperation::LogicalOr:
      return BinaryOperation::LogicalOr;
  }
  return BinaryOperation::Add;
}

}  // namespace

struct PlanLowerer::ExpressionLowering {
  enum class LeafKind : std::uint8_t {
    None,
    Representative,
    CoveringIndex,
    Column,
    Literal,
    LiteralToken,
    Parameter,
    RowId,
    AggregateCall,
    Subquery,
    CurrentTime,
    Unsupported,
  };

  enum class EmissionPhase : std::uint8_t {
    Enter,
    ReachedOnceValue,
    UnaryOperand,
    GeneralUnaryOperand,
    CastOperand,
    AffinityOperand,
    RaiseMessage,
    BetweenOperand,
    BetweenLow,
    BetweenHigh,
    CaseBase,
    CaseWhen,
    CaseThen,
    CaseElse,
    BinaryLeft,
    BinaryRight,
    LogicalCoercion,
    QueryLogicalFirst,
    QueryLogicalSecond,
    ScalarArgument,
    CoalesceArgument,
    ConditionalTest,
    ConditionalValue,
    ConditionalDefault,
    BranchValue,
    BranchSecond,
    BranchComplete,
    BranchOpposite,
    BranchBindLocal,
    ComparisonLeft,
    ComparisonRight,
    TruthOperand,
    BranchComparisonFirst,
    BranchComparisonSecond,
    MembershipBuildValue,
    MembershipOperand,
    MembershipLinearValue,
    MembershipValueResult,
    MembershipBranchResult,
  };

  struct MembershipTargets {
    Label matched;
    Label missing;
    Label unknown;
  };

  enum class ValueDestination : std::uint8_t {
    Fixed,
    Preferred,
  };

  struct EmissionRequest {
    BoundExpressionId expression{0};
    RegisterId output{0};
    ValueDestination destination = ValueDestination::Fixed;
    ConstantFactoring factoring = ConstantFactoring::Enabled;
    std::optional<Label> target{};
    ConditionalBranch branch = ConditionalBranch::False;
    bool jump_on_null = false;
    std::optional<MembershipTargets> membership{};
  };

  struct EmissionFrame {
    EmissionRequest request;
    EmissionPhase phase = EmissionPhase::Enter;
    std::size_t next_argument = 0;
    RegisterId first_argument{0};
    SymbolId function{0};
    SymbolId collation{0};
    BoundExpressionId other{0};
    std::optional<Label> end{};
    std::optional<Label> next{};
    std::optional<Label> skipped{};
    std::optional<Label> local{};
    bool first_null_edge = false;
    bool right_first = false;
    bool close_membership_relation = false;
    RegisterId value_register{0};
    RegisterId null_register{0};
    std::optional<RelationId> relation{};
    ConstantId one{0};
    ConstantId zero{0};
    ConstantId null{0};
  };

  struct EmissionComplete {
    std::optional<RegisterId> value{};
  };

  using EmissionStep = std::variant<EmissionComplete, EmissionRequest>;
  using EmissionStepResult = LoweringResult<EmissionStep>;

  PlanLowerer& self;

  [[nodiscard]] std::expected<bool, PlanLoweringErrorCode> HasEffectiveOuterOnOrigin(
      BoundExpressionId id) const {
    const auto& properties = self.Expression(id).properties;
    if (!properties.on_origin.has_value()) {
      return false;
    }
    const auto ordinal = properties.on_origin->source_ordinal();
    if (ordinal == 0U || ordinal >= kMaximumSelectSources ||
        self.active_streaming_core_ == nullptr ||
        self.active_streaming_core_->access_plan == nullptr ||
        self.active_streaming_core_->bound == nullptr) {
      return std::unexpected(PlanLoweringErrorCode::InternalInvariant);
    }
    const auto* select = std::get_if<BoundSelectCore>(self.active_streaming_core_->bound);
    if (select == nullptr || ordinal >= select->table_sources.size()) {
      return std::unexpected(PlanLoweringErrorCode::InternalInvariant);
    }
    const auto declared = select->table_sources[ordinal].join;
    const bool effective_outer = (self.active_streaming_core_->access_plan->outer_on_owners &
                                  (std::uint64_t{1} << ordinal)) != 0U;
    return properties.on_origin->IsOuter(
        SourceJoinPreservesLeft(declared) || SourceJoinPreservesRight(declared), effective_outer);
  }

  [[nodiscard]] std::expected<BoundTruthHint, PlanLoweringErrorCode> NativeTruthHint(
      BoundExpressionId id) const {
    const auto outer = HasEffectiveOuterOnOrigin(id);
    if (!outer.has_value()) {
      return std::unexpected(outer.error());
    }
    return *outer ? BoundTruthHint::None : self.Expression(id).properties.truth_hint;
  }

  [[nodiscard]] std::expected<bool, PlanLoweringErrorCode> IsConstantNotJoin(
      BoundExpressionId id) const {
    std::optional<PlanLoweringErrorCode> failure;
    const bool constant = binder_detail::InspectConstantExpression(
        self.expressions_, self.functions_, id, binder_detail::ConstantExpressionMode::Value,
        [this, &failure](BoundExpressionId current) {
          using Control = binder_detail::ExpressionWalkControl;
          const auto outer = HasEffectiveOuterOnOrigin(current);
          if (!outer.has_value()) {
            failure = outer.error();
            return Control::Abort;
          }
          return *outer ? Control::Abort : Control::Continue;
        });
    if (failure.has_value()) {
      return std::unexpected(*failure);
    }
    return constant;
  }

  [[nodiscard]] LoweringResult<void> NativeOriginFailure(PlanLoweringErrorCode code) {
    return std::unexpected(self.RecordFailure(PlanLoweringError{
        .code = code, .detail = "expression ON origin has no valid core metadata"}));
  }

  [[nodiscard]] std::expected<std::optional<BoundExpressionId>, PlanLoweringErrorCode>
  SimplifiedLogicalOperand(const BoundBinaryExpression& binary) const {
    return SelectLogicalOperand(self.expressions_, binary,
                                [this](BoundExpressionId id) { return NativeTruthHint(id); });
  }

  [[nodiscard]] bool ExpressionHasSubqueryFlag(BoundExpressionId id) const noexcept {
    return self.Expression(id).properties.has_subquery_flag;
  }

  [[nodiscard]] std::optional<BoundExpressionId> NumericLiteralOperand(BoundExpressionId id) const {
    const auto root = UnaliasedExpressionId(self.expressions_, id);
    const auto& payload = self.Expression(root).payload;
    if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&payload); token != nullptr) {
      return token->kind == LiteralKind::Integer || token->kind == LiteralKind::Real
                 ? std::optional{root}
                 : std::nullopt;
    }
    const auto* literal = std::get_if<BoundLiteralExpression>(&payload);
    if (literal == nullptr) {
      return std::nullopt;
    }
    if (literal->numeric_token_kind.has_value()) {
      assert(*literal->numeric_token_kind == LiteralKind::Integer ||
             *literal->numeric_token_kind == LiteralKind::Real);
      return root;
    }
    return BoundExpressionIntegerLiteralValue(self.expressions_, root).has_value()
               ? std::optional{root}
               : std::nullopt;
  }

  [[nodiscard]] static const BoundTableSource* FindSource(const PlanLowerer* frame,
                                                          BoundSourceId source) noexcept {
    while (frame != nullptr) {
      if (frame->bound_select_ == nullptr) {
        return nullptr;
      }
      for (const BoundQueryCore& core : frame->bound_select_->query_cores()) {
        const auto* select = std::get_if<BoundSelectCore>(&core);
        if (select == nullptr) {
          continue;
        }
        const auto found = std::ranges::find(select->table_sources, source, &BoundTableSource::id);
        if (found != select->table_sources.end()) {
          return &*found;
        }
      }
      frame = frame->lexical_parent_.has_value() ? frame->lexical_parent_->frame : nullptr;
    }
    return nullptr;
  }

  [[nodiscard]] static bool SourceCanBeNullExtended(const PlanLowerer* frame,
                                                    BoundSourceId source) noexcept {
    while (frame != nullptr) {
      if (frame->bound_select_ == nullptr) {
        return false;
      }
      for (const BoundQueryCore& core : frame->bound_select_->query_cores()) {
        const auto* select = std::get_if<BoundSelectCore>(&core);
        if (select == nullptr) {
          continue;
        }
        const auto found = std::ranges::find(select->table_sources, source, &BoundTableSource::id);
        if (found == select->table_sources.end()) {
          continue;
        }
        const auto index =
            static_cast<std::size_t>(std::distance(select->table_sources.begin(), found));
        if (index != 0U && SourceJoinPreservesLeft(found->join)) {
          return true;
        }
        return std::ranges::any_of(
            select->table_sources.begin() + static_cast<std::ptrdiff_t>(index + 1U),
            select->table_sources.end(), [](const BoundTableSource& candidate) {
              return SourceJoinPreservesRight(candidate.join);
            });
      }
      frame = frame->lexical_parent_.has_value() ? frame->lexical_parent_->frame : nullptr;
    }
    return true;
  }

  [[nodiscard]] bool ExpressionMayBeNull(BoundExpressionId id) const noexcept {
    while (true) {
      const BoundExpression& expression = self.Expression(id);
      const auto* unary = std::get_if<BoundUnaryExpression>(&expression.payload);
      if (unary == nullptr || (unary->operation != BoundUnaryOperation::Positive &&
                               unary->operation != BoundUnaryOperation::Negative)) {
        break;
      }
      id = unary->operand;
    }

    const BoundExpression& expression = self.Expression(id);
    if (std::holds_alternative<BoundLiteralTokenExpression>(expression.payload)) {
      return false;
    }
    if (const auto* literal = std::get_if<BoundLiteralExpression>(&expression.payload);
        literal != nullptr) {
      return literal->value.type() == SqlValueType::Null;
    }
    if (const auto* rowid = std::get_if<BoundRowIdExpression>(&expression.payload);
        rowid != nullptr) {
      return SourceCanBeNullExtended(&self, rowid->source);
    }
    const auto* column = std::get_if<BoundColumnExpression>(&expression.payload);
    if (column == nullptr || column->column.value() >= self.source_columns_.size()) {
      return true;
    }
    const BoundSourceColumn& source_column = self.source_columns_[column->column.value()];
    if (SourceCanBeNullExtended(&self, source_column.source)) {
      return true;
    }
    if (source_column.rowid_alias) {
      return false;
    }
    const BoundTableSource* source = FindSource(&self, source_column.source);
    if (source == nullptr || !source->table.has_value() ||
        !source_column.catalog_column.has_value() || self.bound_select_->catalog() == nullptr) {
      return true;
    }
    const CatalogTable& table = self.bound_select_->catalog()->table(*source->table);
    const std::size_t col_idx = (*source_column.catalog_column).value;
    if (col_idx >= table.columns.size()) {
      return true;
    }
    return !table.columns[col_idx].effective_not_null_conflict.has_value();
  }

  [[nodiscard]] LoweringResult<void> EmitRegisterBranch(RegisterId value, Label target,
                                                        ConditionalBranch branch,
                                                        bool jump_on_null) {
    const JumpCondition condition =
        branch == ConditionalBranch::True
            ? (jump_on_null ? JumpCondition::IfTrueOrNull : JumpCondition::IfTrue)
            : (jump_on_null ? JumpCondition::IfFalseOrNull : JumpCondition::IfFalse);
    return self.EmitJumpIf(value, condition, target);
  }

  [[nodiscard]] LoweringResult<void> FinishTruthTest(RegisterId operand,
                                                     const BoundTruthTestExpression& truth_test,
                                                     RegisterId destination) {
    const std::int64_t matching = truth_test.negated ? 0 : 1;
    const std::int64_t nonmatching = truth_test.negated ? 1 : 0;
    auto matching_constant = matching == 0 ? self.EnsureZeroConstant() : self.EnsureOneConstant();
    auto nonmatching_constant =
        nonmatching == 0 ? self.EnsureZeroConstant() : self.EnsureOneConstant();
    if (!matching_constant.has_value()) {
      return std::unexpected(matching_constant.error());
    }
    if (!nonmatching_constant.has_value()) {
      return std::unexpected(nonmatching_constant.error());
    }
    auto match = self.CreateLabel();
    auto end = self.CreateLabel();
    if (!match.has_value()) {
      return std::unexpected(match.error());
    }
    if (!end.has_value()) {
      return std::unexpected(end.error());
    }
    if (auto loaded = self.Append(LoadConstantInstruction{
            .constant = *nonmatching_constant,
            .output = destination,
        });
        !loaded.has_value()) {
      return loaded;
    }
    const JumpCondition condition = truth_test.expected == BoundTruthValue::True
                                        ? JumpCondition::IfTrue
                                        : JumpCondition::IfFalse;
    if (auto jumped = self.EmitJumpIf(operand, condition, *match); !jumped.has_value()) {
      return jumped;
    }
    if (auto jumped = self.EmitJump(*end); !jumped.has_value()) {
      return jumped;
    }
    if (auto bound = self.BindLabel(*match); !bound.has_value()) {
      return bound;
    }
    if (auto loaded = self.Append(LoadConstantInstruction{
            .constant = *matching_constant,
            .output = destination,
        });
        !loaded.has_value()) {
      return loaded;
    }
    return self.BindLabel(*end);
  }

  [[nodiscard]] LoweringResult<void> FinishConditionalArm(Label end, Label next) {
    if (auto jumped = self.EmitJump(end); !jumped.has_value()) {
      return jumped;
    }
    return self.BindLabel(next);
  }

  [[nodiscard]] LoweringResult<void> FinishConditionalNull(RegisterId destination, Label end) {
    auto null_constant = self.EnsureNullConstant();
    if (!null_constant.has_value()) {
      return std::unexpected(null_constant.error());
    }
    if (auto loaded =
            self.Append(LoadConstantInstruction{.constant = *null_constant, .output = destination});
        !loaded.has_value()) {
      return loaded;
    }
    return self.BindLabel(end);
  }

  [[nodiscard]] LoweringResult<void> EmitLogicalCoercion(RegisterId input, RegisterId destination) {
    return self.Append(BinaryInstruction{
        .operation = BinaryOperation::LogicalOr,
        .left = input,
        .right = input,
        .output = destination,
    });
  }

  [[nodiscard]] LoweringResult<void> EmitBinaryResult(BinaryOperation operation,
                                                      const std::array<RegisterId, 2>& operands,
                                                      RegisterId destination) {
    return self.Append(BinaryInstruction{
        .operation = operation,
        .left = operands[0],
        .right = operands[1],
        .output = destination,
    });
  }

  [[nodiscard]] LoweringResult<void> EmitComparisonResult(
      const BoundComparisonExpression& comparison, const std::array<RegisterId, 2>& operands,
      RegisterId destination) {
    auto collation = self.CollationSymbol(comparison.collation);
    if (!collation.has_value()) {
      return std::unexpected(collation.error());
    }
    return self.Append(CompareInstruction{
        .comparison = comparison.comparison,
        .affinity = comparison.affinity,
        .collation = *collation,
        .left = operands[0],
        .right = operands[1],
        .output = destination,
    });
  }

  [[nodiscard]] LeafKind ClassifyLeaf(BoundExpressionId id) const noexcept {
    if (self.grouped_aggregate_query_ && self.agg_state_.has_value() &&
        self.read_registers_->aggregate_expression_source ==
            lowering_internal::AggregateExpressionSource::Representative &&
        id.value() < self.agg_state_->grouped_key_expression_registers.size() &&
        self.agg_state_->grouped_key_expression_registers[id.value()].has_value()) {
      return LeafKind::Representative;
    }
    if (id.value() < self.covering_index_expressions_.size() &&
        self.covering_index_expressions_[id.value()].has_value() &&
        (!(self.grouped_aggregate_query_ || self.global_representative_query_) ||
         self.read_registers_->aggregate_expression_source ==
             lowering_internal::AggregateExpressionSource::AccessRow)) {
      return LeafKind::CoveringIndex;
    }
    const auto& payload = self.Expression(id).payload;
    if (std::holds_alternative<BoundColumnExpression>(payload)) {
      return LeafKind::Column;
    }
    if (std::holds_alternative<BoundLiteralExpression>(payload)) {
      return LeafKind::Literal;
    }
    if (std::holds_alternative<BoundLiteralTokenExpression>(payload)) {
      return LeafKind::LiteralToken;
    }
    if (std::holds_alternative<BoundParameterExpression>(payload)) {
      return LeafKind::Parameter;
    }
    if (std::holds_alternative<BoundRowIdExpression>(payload)) {
      return LeafKind::RowId;
    }
    if (std::holds_alternative<BoundAggregateCallExpression>(payload)) {
      return LeafKind::AggregateCall;
    }
    if (std::holds_alternative<BoundSubqueryExpression>(payload)) {
      return LeafKind::Subquery;
    }
    if (std::holds_alternative<BoundCurrentTimeExpression>(payload)) {
      return LeafKind::CurrentTime;
    }
    if (payload.valueless_by_exception()) [[unlikely]] {
      return LeafKind::Unsupported;
    }
    return LeafKind::None;
  }

  [[nodiscard]] LoweringResult<void> EmitClassifiedLeaf(LeafKind kind, BoundExpressionId id,
                                                        RegisterId destination) {
    switch (kind) {
      case LeafKind::Representative:
        return self.Append(CopyInstruction{
            .input = AssumeValue(
                AssumeValue(self.agg_state_).grouped_key_expression_registers[id.value()]),
            .output = destination,
        });
      case LeafKind::CoveringIndex: {
        const CoveringIndexExpressionBinding& binding =
            AssumeValue(self.covering_index_expressions_[id.value()]);
        return self.Append(ReadFieldInstruction{
            .cursor = binding.cursor,
            .field = binding.field,
            .output = destination,
        });
      }
      case LeafKind::Column:
        return self.EmitColumnValue(std::get<BoundColumnExpression>(self.Expression(id).payload),
                                    destination);
      case LeafKind::LiteralToken:
        if (!self.literal_constants_[id.value()].has_value()) {
          auto constant = self.MaterializeLiteralConstant(
              std::get<BoundLiteralTokenExpression>(self.Expression(id).payload),
              self.Expression(id).span);
          if (!constant.has_value()) {
            return std::unexpected(constant.error());
          }
          self.literal_constants_[id.value()] = *constant;
        }
        [[fallthrough]];
      case LeafKind::Literal: {
        const CompactOptionalBytecodeId<ConstantId> constant = self.literal_constants_[id.value()];
        if (!constant.has_value()) {
          return std::unexpected(self.InternalFailure("bound literal has no bytecode constant"));
        }
        return self.Append(LoadConstantInstruction{
            .constant = AssumeValue(constant),
            .output = destination,
        });
      }
      case LeafKind::Parameter:
        return self.Append(LoadParameterInstruction{
            .parameter = ParameterId{std::get<BoundParameterExpression>(self.Expression(id).payload)
                                         .parameter.value()},
            .output = destination,
        });
      case LeafKind::RowId:
        return self.EmitRowIdValue(std::get<BoundRowIdExpression>(self.Expression(id).payload),
                                   destination);
      case LeafKind::AggregateCall:
        return self.EmitAggregateResult(
            std::get<BoundAggregateCallExpression>(self.Expression(id).payload), destination);
      case LeafKind::Subquery:
        return self.EmitSubqueryValue(
            std::get<BoundSubqueryExpression>(self.Expression(id).payload).query, destination);
      case LeafKind::CurrentTime: {
        const auto& payload = std::get<BoundCurrentTimeExpression>(self.Expression(id).payload);
        const CurrentTimeKind time_kind =
            payload.kind == LiteralKind::CurrentDate
                ? CurrentTimeKind::Date
                : (payload.kind == LiteralKind::CurrentTime ? CurrentTimeKind::Time
                                                            : CurrentTimeKind::Timestamp);
        return self.Append(CurrentTimeInstruction{.kind = time_kind, .output = destination});
      }
      case LeafKind::Unsupported:
      case LeafKind::None:
        break;
    }
    return std::unexpected(self.InternalFailure("bound expression kind is unsupported"));
  }

  [[nodiscard]] static EmissionStepResult CompleteEmission(
      LoweringResult<void> emitted = {}, std::optional<RegisterId> value = std::nullopt) {
    if (!emitted.has_value()) {
      return std::unexpected(emitted.error());
    }
    return EmissionStep{EmissionComplete{.value = value}};
  }

  [[nodiscard]] static EmissionStepResult CompleteValueEmission(RegisterId output,
                                                                LoweringResult<void> emitted = {}) {
    return CompleteEmission(emitted, output);
  }

  [[nodiscard]] EmissionStepResult DescendValue(
      BoundExpressionId id, RegisterId output,
      ValueDestination destination = ValueDestination::Fixed,
      std::optional<ConstantFactoring> factoring = std::nullopt) const {
    return EmissionStep{EmissionRequest{
        .expression = id,
        .output = output,
        .destination = destination,
        .factoring = factoring.value_or(self.statement_.constant_factoring),
    }};
  }

  [[nodiscard]] EmissionStepResult DescendPreferred(BoundExpressionId id) {
    auto home = self.Home(id);
    if (!home.has_value()) {
      return std::unexpected(home.error());
    }
    return DescendValue(id, *home, ValueDestination::Preferred);
  }

  [[nodiscard]] EmissionStepResult DescendBranch(BoundExpressionId id, Label target,
                                                 ConditionalBranch branch,
                                                 bool jump_on_null) const {
    return EmissionStep{EmissionRequest{.expression = id,
                                        .factoring = self.statement_.constant_factoring,
                                        .target = target,
                                        .branch = branch,
                                        .jump_on_null = jump_on_null}};
  }

  [[nodiscard]] EmissionStepResult DescendMembership(BoundExpressionId id, Label matched,
                                                     Label missing, Label unknown) const {
    return EmissionStep{EmissionRequest{
        .expression = id,
        .factoring = self.statement_.constant_factoring,
        .membership =
            MembershipTargets{.matched = matched, .missing = missing, .unknown = unknown}}};
  }

  [[nodiscard]] LoweringResult<void> EmitExpression(BoundExpressionId id, RegisterId destination) {
    if (id.value() >= self.expressions_.size()) [[unlikely]] {
      return std::unexpected(self.InternalFailure("bound expression ID is out of range"));
    }
    const LeafKind leaf = ClassifyLeaf(id);
    if (leaf != LeafKind::None) {
      return EmitClassifiedLeaf(leaf, id, destination);
    }
    return EmitExpressionLoop(id, destination);
  }

  [[nodiscard]] LoweringResult<void> EmitConditionalBranch(BoundExpressionId id, Label target,
                                                           ConditionalBranch branch,
                                                           bool jump_on_null) {
    if (id.value() < self.expressions_.size()) [[likely]] {
      const BoundExpression& expr = self.expressions_[id.value()];
      if (const auto* cmp = std::get_if<BoundComparisonExpression>(&expr.payload);
          cmp != nullptr && !expr.properties.has_subquery_flag &&
          ClassifyLeaf(id) == LeafKind::None && cmp->left.value() < self.expressions_.size() &&
          cmp->right.value() < self.expressions_.size()) [[likely]] {
        const LeafKind left_leaf = ClassifyLeaf(cmp->left);
        const LeafKind right_leaf = ClassifyLeaf(cmp->right);
        if (left_leaf != LeafKind::None && right_leaf != LeafKind::None) [[likely]] {
          auto output = self.Home(id);
          if (!output.has_value()) {
            return std::unexpected(output.error());
          }
          auto left_reg = self.Home(cmp->left);
          if (!left_reg.has_value()) {
            return std::unexpected(left_reg.error());
          }
          if (auto emitted = EmitClassifiedLeaf(left_leaf, cmp->left, *left_reg);
              !emitted.has_value()) {
            return emitted;
          }
          auto right_reg = self.Home(cmp->right);
          if (!right_reg.has_value()) {
            return std::unexpected(right_reg.error());
          }
          if (auto emitted = EmitClassifiedLeaf(right_leaf, cmp->right, *right_reg);
              !emitted.has_value()) {
            return emitted;
          }
          if (auto compared = EmitComparisonResult(*cmp, {*left_reg, *right_reg}, *output);
              !compared.has_value()) {
            return compared;
          }
          return EmitRegisterBranch(*output, target, branch, jump_on_null);
        }
      }
    }
    return EmitOperationLoop(EmissionRequest{.expression = id,
                                             .factoring = self.statement_.constant_factoring,
                                             .target = target,
                                             .branch = branch,
                                             .jump_on_null = jump_on_null});
  }

  [[nodiscard]] LoweringResult<void> EmitExpressionLoop(BoundExpressionId id,
                                                        RegisterId destination) {
    return EmitOperationLoop(EmissionRequest{
        .expression = id, .output = destination, .factoring = self.statement_.constant_factoring});
  }

  [[nodiscard]] LoweringResult<void> EmitOperationLoop(EmissionRequest request);
  [[nodiscard]] LoweringResult<OnceExpressionSite> AllocateReachedOnceSite(
      BoundExpressionId expression);
  [[nodiscard]] EmissionStepResult BeginReachedOnceEmission(EmissionFrame& frame);
  [[nodiscard]] LoweringResult<void> EmitNegativeNumericLiteral(const EmissionRequest& request,
                                                                BoundExpressionId operand);
  [[nodiscard]] EmissionStepResult BeginValueEmission(EmissionFrame& frame);
  [[nodiscard]] EmissionStepResult BeginScalarEmission(EmissionFrame& frame,
                                                       const BoundScalarCallExpression& call);
  [[nodiscard]] EmissionStepResult NextScalarArgument(EmissionFrame& frame,
                                                      const BoundScalarCallExpression& call);
  [[nodiscard]] EmissionStepResult NextCaseEmission(EmissionFrame& frame,
                                                    const BoundCaseExpression& case_expr);
  [[nodiscard]] EmissionStepResult NextConditionalEmission(
      EmissionFrame& frame, const BoundConditionalExpression& conditional);
  [[nodiscard]] EmissionStepResult BeginBranchEmission(EmissionFrame& frame);
  [[nodiscard]] EmissionStepResult BeginMembershipEmission(EmissionFrame& frame);
  [[nodiscard]] EmissionStepResult NextMembershipBuild(EmissionFrame& frame,
                                                       const BoundInExpression& membership);
  [[nodiscard]] EmissionStepResult NextLinearMembership(EmissionFrame& frame,
                                                        const BoundInExpression& membership);
  [[nodiscard]] EmissionStepResult EmitLeafBranch(EmissionFrame& frame, LeafKind leaf);
  [[nodiscard]] EmissionStepResult BeginComparisonBranchEmission(
      EmissionFrame& frame, const BoundComparisonExpression& comparison);
  [[nodiscard]] EmissionStepResult ResumeEmission(EmissionFrame& frame,
                                                  std::optional<RegisterId> child_value);
  [[nodiscard]] EmissionStepResult ResumeMembershipEmission(EmissionFrame& frame,
                                                            const BoundExpressionPayload& payload,
                                                            std::optional<RegisterId> child_value);
  [[nodiscard]] EmissionStepResult FinishMembershipValue(EmissionFrame& frame);
  [[nodiscard]] EmissionStepResult FinishQueryLogicalEmission(EmissionFrame& frame,
                                                              RegisterId second);
};

LoweringResult<void> PlanLowerer::ExpressionLowering::EmitOperationLoop(EmissionRequest request) {
  compiler_detail::ContinuationStack<EmissionFrame, 8U> pending;
  EmissionFrame current{.request = request};
  std::optional<RegisterId> child_value;
  bool resume = false;
  while (true) {
    const RestoreConstantFactoring restore{
        .mode = self.statement_.constant_factoring,
        .previous = std::exchange(self.statement_.constant_factoring, current.request.factoring),
    };
    auto step = resume                                   ? ResumeEmission(current, child_value)
                : current.request.membership.has_value() ? BeginMembershipEmission(current)
                : current.request.target.has_value()     ? BeginBranchEmission(current)
                                                         : BeginValueEmission(current);
    resume = false;
    if (!step.has_value()) {
      return std::unexpected(step.error());
    }
    if (const auto* child = std::get_if<EmissionRequest>(&*step); child != nullptr) {
      const EmissionRequest next = *child;
      pending.Push(EmissionFrame{current});
      current = EmissionFrame{.request = next};
      continue;
    }
    const auto completed = std::get<EmissionComplete>(*step).value;
    const bool requires_value =
        !current.request.target.has_value() && !current.request.membership.has_value();
    const bool wrong_value =
        !completed.has_value() || (current.request.destination == ValueDestination::Fixed &&
                                   completed != current.request.output);
    if (requires_value ? wrong_value : completed.has_value()) {
      return std::unexpected(
          self.InternalFailure("expression completion does not match its requested destination"));
    }
    if (pending.empty()) {
      return {};
    }
    current = pending.Pop();
    child_value = completed;
    resume = true;
  }
}

LoweringResult<OnceExpressionSite> PlanLowerer::ExpressionLowering::AllocateReachedOnceSite(
    BoundExpressionId expression) {
  auto result = self.ConvertProgramResult(AssumeValue(self.builder_).AllocateRegisters(1),
                                          "unable to allocate a reached-once expression result");
  if (!result.has_value()) {
    return std::unexpected(result.error());
  }
  auto site = self.ConvertProgramResult(AssumeValue(self.builder_).AddOnceSite(),
                                        "unable to allocate an expression once site");
  if (!site.has_value()) {
    return std::unexpected(site.error());
  }
  return OnceExpressionSite{.expression = expression, .result = *result, .site = *site};
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::BeginReachedOnceEmission(EmissionFrame& frame) {
  auto* traversal = self.statement_.once_generation;
  const bool replay = traversal != nullptr && traversal->replay;
  const bool callable = traversal != nullptr && traversal->form == OnceEmissionForm::Callable;
  auto binding = [&]() -> LoweringResult<OnceExpressionSite> {
    if (!replay) {
      auto site = AllocateReachedOnceSite(frame.request.expression);
      if (!site.has_value()) {
        return std::unexpected(site.error());
      }
      if (callable) {
        auto entry = self.CreateLabel();
        if (!entry.has_value()) {
          return std::unexpected(entry.error());
        }
        auto last = self.CreateLabel();
        if (!last.has_value()) {
          return std::unexpected(last.error());
        }
        auto subroutine = self.ConvertProgramResult(
            AssumeValue(self.builder_).AddSubroutine(*entry, *last, SubroutineKind::Read),
            "unable to register an original VALUES once definition");
        if (!subroutine.has_value()) {
          return std::unexpected(subroutine.error());
        }
        site->callable =
            OnceCallable{.frame = &self, .subroutine = *subroutine, .entry = *entry, .last = *last};
      }
      return *site;
    }
    if (traversal->next_site >= traversal->sites.size() ||
        traversal->sites[traversal->next_site].expression != frame.request.expression) {
      return std::unexpected(self.InternalFailure("once generation sequence differs"));
    }
    return traversal->sites[traversal->next_site++];
  }();
  if (!binding.has_value()) {
    return std::unexpected(binding.error());
  }
  if (binding->callable.has_value() != callable) {
    return std::unexpected(self.InternalFailure("once generation form differs"));
  }
  std::optional<Label> end;
  if (!callable) {
    auto label = self.CreateLabel();
    if (!label.has_value()) {
      return std::unexpected(label.error());
    }
    end = *label;
  }
  if (!replay) {
    self.statement_.once_expression_results.push_back(binding->result);
    if (traversal != nullptr) {
      traversal->sites.push_back(*binding);
      ++traversal->next_site;
    }
  }
  if (callable) {
    const RegisterId result = frame.request.destination == ValueDestination::Preferred
                                  ? binding->result
                                  : frame.request.output;
    return CompleteValueEmission(
        result, self.EmitSubroutineValue(binding->callable->subroutine, binding->result, result));
  }
  auto gated = self.ConvertProgramResult(AssumeValue(self.builder_).EmitOnce(binding->site, *end),
                                         "unable to emit a reached-once expression gate");
  if (!gated.has_value()) {
    return std::unexpected(gated.error());
  }
  frame.phase = EmissionPhase::ReachedOnceValue;
  frame.end = *end;
  return DescendValue(frame.request.expression, binding->result, ValueDestination::Fixed,
                      ConstantFactoring::Disabled);
}

LoweringResult<void> PlanLowerer::ExpressionLowering::EmitNegativeNumericLiteral(
    const EmissionRequest& request, BoundExpressionId operand) {
  auto& constant = self.literal_constants_[request.expression.value()];
  if (!constant.has_value()) {
    auto generated = [&]() -> LoweringResult<ConstantId> {
      const auto& expression = self.Expression(operand);
      if (const auto* token = std::get_if<BoundLiteralTokenExpression>(&expression.payload);
          token != nullptr) {
        return self.MaterializeLiteralConstant(*token, expression.span, true);
      }
      const auto& literal = std::get<BoundLiteralExpression>(expression.payload);
      if (literal.numeric_token_kind.has_value()) {
        const BoundSelect* owner = self.QueryOwner();
        if (owner == nullptr) {
          return std::unexpected(self.InternalFailure("numeric literal has no source owner"));
        }
        auto token = Slice(owner->source(), expression.span);
        if (!token.has_value()) {
          return std::unexpected(self.InternalFailure("numeric token is outside its source owner"));
        }
        return self.MaterializeLiteralConstant(
            {.kind = *literal.numeric_token_kind, .token = *token}, expression.span, true);
      }
      const auto integer = BoundExpressionIntegerLiteralValue(self.expressions_, operand);
      if (!integer.has_value()) {
        return std::unexpected(
            self.InternalFailure("numeric literal has no bounded integer value"));
      }
      return self.AddConstant(SqlValue::Integer(-static_cast<std::int64_t>(*integer)));
    }();
    if (!generated.has_value()) {
      return std::unexpected(generated.error());
    }
    constant = *generated;
  }
  return self.Append(LoadConstantInstruction{.constant = *constant, .output = request.output});
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::BeginValueEmission(EmissionFrame& frame) {
  while (true) {
    const auto id = frame.request.expression;
    const auto output = frame.request.output;
    if (id.value() >= self.expressions_.size()) [[unlikely]] {
      return CompleteValueEmission(
          output, std::unexpected(self.InternalFailure("bound expression ID is out of range")));
    }
    const LeafKind leaf = ClassifyLeaf(id);
    if (leaf != LeafKind::None) {
      return CompleteValueEmission(output, EmitClassifiedLeaf(leaf, id, output));
    }
    if (self.statement_.constant_factoring == ConstantFactoring::Enabled &&
        PlanLowerer::IsReachedFunctionRoot(self.Expression(id))) {
      auto constant = IsConstantNotJoin(id);
      if (!constant.has_value()) {
        return CompleteEmission(NativeOriginFailure(constant.error()));
      }
      if (*constant) {
        return BeginReachedOnceEmission(frame);
      }
    }
    const auto& payload = self.Expression(id).payload;
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      frame.request.expression = alias->target;
      continue;
    }
    if (const auto* likelihood = std::get_if<BoundLikelihoodExpression>(&payload);
        likelihood != nullptr) {
      frame.request.expression = likelihood->operand;
      continue;
    }
    if (const auto* collate = std::get_if<BoundCollateExpression>(&payload); collate != nullptr) {
      frame.request.expression = collate->operand;
      continue;
    }
    if (const auto* cast = std::get_if<BoundCastExpression>(&payload); cast != nullptr) {
      frame.phase = EmissionPhase::CastOperand;
      return DescendPreferred(cast->operand);
    }
    if (const auto* aff = std::get_if<BoundAffinityExpression>(&payload); aff != nullptr) {
      frame.phase = EmissionPhase::AffinityOperand;
      return DescendPreferred(aff->operand);
    }
    if (const auto* raise = std::get_if<BoundRaiseExpression>(&payload); raise != nullptr) {
      if (raise->message.has_value()) {
        frame.phase = EmissionPhase::RaiseMessage;
        return DescendPreferred(*raise->message);
      }
      return CompleteValueEmission(output, self.Append(RaiseInstruction{
                                               .action = BytecodeConflictAction::Ignore,
                                               .output = output,
                                               .message = std::nullopt,
                                           }));
    }
    if (const auto* between = std::get_if<BoundBetweenExpression>(&payload); between != nullptr) {
      auto regs = self.ArgumentBlock(id);
      if (!regs.has_value()) {
        return std::unexpected(regs.error());
      }
      frame.first_argument = *regs;
      frame.value_register = RegisterId{regs->value() + 1U};
      frame.null_register = RegisterId{regs->value() + 2U};
      frame.phase = EmissionPhase::BetweenOperand;
      return DescendValue(between->operand, frame.first_argument, ValueDestination::Fixed);
    }
    if (const auto* case_expr = std::get_if<BoundCaseExpression>(&payload); case_expr != nullptr) {
      auto regs = self.ArgumentBlock(id);
      if (!regs.has_value()) {
        return std::unexpected(regs.error());
      }
      auto end = self.CreateLabel();
      if (!end.has_value()) {
        return std::unexpected(end.error());
      }
      frame.first_argument = *regs;
      frame.value_register = RegisterId{regs->value() + 1U};
      frame.end = *end;
      frame.next_argument = 0U;
      frame.phase = EmissionPhase::CaseBase;
      return DescendValue(case_expr->base, frame.first_argument, ValueDestination::Fixed);
    }
    if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload); unary != nullptr) {
      if (unary->operation == BoundUnaryOperation::Negative) {
        if (const auto operand = NumericLiteralOperand(unary->operand); operand.has_value()) {
          return CompleteValueEmission(output, EmitNegativeNumericLiteral(frame.request, *operand));
        }
        auto zero = self.EnsureZeroConstant();
        if (!zero.has_value()) {
          return std::unexpected(zero.error());
        }
        auto zero_home = self.Home(id);
        if (!zero_home.has_value()) {
          return std::unexpected(zero_home.error());
        }
        if (auto loaded =
                self.Append(LoadConstantInstruction{.constant = *zero, .output = *zero_home});
            !loaded.has_value()) {
          return std::unexpected(loaded.error());
        }
        frame.first_argument = *zero_home;
        frame.phase = EmissionPhase::GeneralUnaryOperand;
        return DescendPreferred(unary->operand);
      }
      frame.phase = EmissionPhase::UnaryOperand;
      return DescendValue(unary->operand, output,
                          unary->operation == BoundUnaryOperation::Positive
                              ? frame.request.destination
                              : ValueDestination::Preferred);
    }
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload); binary != nullptr) {
      auto selected = SimplifiedLogicalOperand(*binary);
      if (!selected.has_value()) {
        return CompleteEmission(NativeOriginFailure(selected.error()));
      }
      if (selected->has_value()) {
        frame.phase = EmissionPhase::LogicalCoercion;
        return DescendValue(**selected, output, ValueDestination::Preferred);
      }
      const bool query_logical =
          (binary->operation == BoundBinaryOperation::LogicalAnd ||
           binary->operation == BoundBinaryOperation::LogicalOr) &&
          (ExpressionHasSubqueryFlag(binary->left) || ExpressionHasSubqueryFlag(binary->right));
      if (query_logical) {
        auto skipped = self.CreateLabel();
        auto done = self.CreateLabel();
        if (!skipped.has_value()) {
          return std::unexpected(skipped.error());
        }
        if (!done.has_value()) {
          return std::unexpected(done.error());
        }
        frame.skipped = *skipped;
        frame.end = *done;
        frame.phase = EmissionPhase::QueryLogicalFirst;
        frame.right_first =
            ExpressionHasSubqueryFlag(binary->left) && !ExpressionHasSubqueryFlag(binary->right);
        const auto first = frame.right_first ? binary->right : binary->left;
        return DescendPreferred(first);
      }
      frame.phase = EmissionPhase::BinaryLeft;
      return DescendPreferred(binary->left);
    }
    if (const auto* call = std::get_if<BoundScalarCallExpression>(&payload); call != nullptr) {
      return BeginScalarEmission(frame, *call);
    }
    if (const auto* coalesce = std::get_if<BoundCoalesceExpression>(&payload);
        coalesce != nullptr) {
      if (coalesce->arguments.empty()) {
        return CompleteEmission(
            std::unexpected(self.InternalFailure("coalesce expression has no arguments")));
      }
      if (coalesce->arguments.size() == 1U) {
        frame.request.expression = coalesce->arguments.front();
        continue;
      }
      auto end = self.CreateLabel();
      if (!end.has_value()) {
        return std::unexpected(end.error());
      }
      frame.end = *end;
      frame.phase = EmissionPhase::CoalesceArgument;
      return DescendValue(coalesce->arguments.front(), output);
    }
    if (const auto* conditional = std::get_if<BoundConditionalExpression>(&payload);
        conditional != nullptr) {
      if (conditional->arguments.size() < 2U) {
        return CompleteEmission(
            std::unexpected(self.InternalFailure("conditional expression has too few arguments")));
      }
      auto end = self.CreateLabel();
      if (!end.has_value()) {
        return std::unexpected(end.error());
      }
      frame.end = *end;
      return NextConditionalEmission(frame, *conditional);
    }
    if (const auto* comparison = std::get_if<BoundComparisonExpression>(&payload);
        comparison != nullptr) {
      frame.phase = EmissionPhase::ComparisonLeft;
      return DescendPreferred(comparison->left);
    }
    if (const auto* truth = std::get_if<BoundTruthTestExpression>(&payload); truth != nullptr) {
      frame.phase = EmissionPhase::TruthOperand;
      return DescendPreferred(truth->operand);
    }
    if (const auto* membership = std::get_if<BoundInExpression>(&payload); membership != nullptr) {
      auto matched = self.CreateLabel();
      auto missing = self.CreateLabel();
      auto unknown = self.CreateLabel();
      auto done = self.CreateLabel();
      auto one = self.EnsureOneConstant();
      auto zero = self.EnsureZeroConstant();
      auto null = self.EnsureNullConstant();
      if (!matched.has_value()) {
        return std::unexpected(matched.error());
      }
      if (!missing.has_value()) {
        return std::unexpected(missing.error());
      }
      if (!unknown.has_value()) {
        return std::unexpected(unknown.error());
      }
      if (!done.has_value()) {
        return std::unexpected(done.error());
      }
      if (!one.has_value()) {
        return std::unexpected(one.error());
      }
      if (!zero.has_value()) {
        return std::unexpected(zero.error());
      }
      if (!null.has_value()) {
        return std::unexpected(null.error());
      }
      frame.next = *matched;
      frame.skipped = *missing;
      frame.local = *unknown;
      frame.end = *done;
      frame.one = *one;
      frame.zero = *zero;
      frame.null = *null;
      frame.phase = EmissionPhase::MembershipValueResult;
      return DescendMembership(id, *matched, *missing, *unknown);
    }
    return CompleteEmission(
        std::unexpected(self.InternalFailure("value continuation has no typed operation")));
  }
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::BeginScalarEmission(EmissionFrame& frame,
                                                     const BoundScalarCallExpression& call) {
  const auto id = frame.request.expression;
  const auto output = frame.request.output;
  auto argument_block = self.ArgumentBlock(id);
  if (!argument_block.has_value()) {
    return std::unexpected(argument_block.error());
  }
  frame.first_argument = *argument_block;
  auto function = self.FunctionSymbol(call.function);
  auto collation = self.CollationSymbol(call.collation);
  if (!function.has_value()) {
    return std::unexpected(function.error());
  }
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  frame.function = *function;
  frame.collation = *collation;
  if (call.function.value() >= self.functions_.size()) {
    return CompleteEmission(
        std::unexpected(self.InternalFailure("bound function ID is out of range")));
  }
  if (call.arguments.size() == 1U &&
      self.functions_[call.function.value()].column_argument_use != ColumnArgumentUse::FullValue &&
      !self.functions_[call.function.value()].uses_collation &&
      call.arguments.front().value() < self.expressions_.size()) {
    if (const auto* column =
            std::get_if<BoundColumnExpression>(&self.Expression(call.arguments.front()).payload);
        column != nullptr) {
      auto direct = self.FindDirectColumnSource(*column);
      if (!direct.has_value()) {
        return std::unexpected(direct.error());
      }
      if (direct->has_value()) {
        return CompleteValueEmission(output, self.Append(CallColumnScalarInstruction{
                                                 .function = frame.function,
                                                 .cursor = (**direct).cursor,
                                                 .field = (**direct).field,
                                                 .argument = frame.first_argument,
                                                 .output = output,
                                                 .real_affinity = (**direct).real_affinity,
                                             }));
      }
    }
  }
  frame.phase = EmissionPhase::ScalarArgument;
  return NextScalarArgument(frame, call);
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::NextScalarArgument(EmissionFrame& frame,
                                                    const BoundScalarCallExpression& call) {
  if (frame.next_argument == call.arguments.size()) {
    return CompleteValueEmission(
        frame.request.output,
        self.Append(CallScalarInstruction{
            .function = frame.function,
            .collation = frame.collation,
            .first_argument = frame.first_argument,
            .argument_count = static_cast<std::uint32_t>(call.arguments.size()),
            .output = frame.request.output,
        }));
  }
  return DescendValue(
      call.arguments[frame.next_argument],
      RegisterId{frame.first_argument.value() + static_cast<std::uint32_t>(frame.next_argument)});
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::NextCaseEmission(EmissionFrame& frame,
                                                  const BoundCaseExpression& case_expr) {
  if (frame.next_argument < case_expr.branches.size()) {
    auto next = self.CreateLabel();
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    frame.next = *next;
    frame.phase = EmissionPhase::CaseWhen;
    return DescendPreferred(case_expr.branches[frame.next_argument].when);
  }
  if (case_expr.else_expression.has_value()) {
    frame.phase = EmissionPhase::CaseElse;
    return DescendValue(*case_expr.else_expression, frame.request.output);
  }
  return CompleteValueEmission(frame.request.output,
                               FinishConditionalNull(frame.request.output, AssumeValue(frame.end)));
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::NextConditionalEmission(
    EmissionFrame& frame, const BoundConditionalExpression& conditional) {
  const std::size_t pair_count = conditional.arguments.size() / 2U;
  if (frame.next_argument < pair_count) {
    auto next = self.CreateLabel();
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    frame.next = *next;
    frame.phase = EmissionPhase::ConditionalTest;
    return DescendBranch(conditional.arguments[frame.next_argument * 2U], *next,
                         ConditionalBranch::False, true);
  }
  if (conditional.arguments.size() % 2U != 0U) {
    frame.phase = EmissionPhase::ConditionalDefault;
    return DescendValue(conditional.arguments.back(), frame.request.output);
  }
  return CompleteValueEmission(frame.request.output,
                               FinishConditionalNull(frame.request.output, AssumeValue(frame.end)));
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::BeginBranchEmission(EmissionFrame& frame) {
  while (true) {
    const auto id = frame.request.expression;
    if (id.value() >= self.expressions_.size()) [[unlikely]] {
      return CompleteEmission(
          std::unexpected(self.InternalFailure("conditional expression ID is out of range")));
    }
    const LeafKind leaf = ClassifyLeaf(id);
    if (leaf == LeafKind::Representative || leaf == LeafKind::CoveringIndex) {
      return EmitLeafBranch(frame, leaf);
    }
    const auto& payload = self.Expression(id).payload;
    if (const auto* binary = std::get_if<BoundBinaryExpression>(&payload);
        binary != nullptr && (binary->operation == BoundBinaryOperation::LogicalAnd ||
                              binary->operation == BoundBinaryOperation::LogicalOr)) {
      auto selected = SimplifiedLogicalOperand(*binary);
      if (!selected.has_value()) {
        return CompleteEmission(NativeOriginFailure(selected.error()));
      }
      if (selected->has_value()) {
        frame.request.expression = **selected;
        continue;
      }
      auto first = binary->left;
      auto second = binary->right;
      if (ExpressionHasSubqueryFlag(first) && !ExpressionHasSubqueryFlag(second)) {
        std::swap(first, second);
      }
      frame.other = second;
      const bool is_and = binary->operation == BoundBinaryOperation::LogicalAnd;
      if ((frame.request.branch == ConditionalBranch::False && is_and) ||
          (frame.request.branch == ConditionalBranch::True && !is_and)) {
        frame.phase = EmissionPhase::BranchSecond;
        return DescendBranch(first, AssumeValue(frame.request.target), frame.request.branch,
                             frame.request.jump_on_null);
      }
      auto other = self.CreateLabel();
      if (!other.has_value()) {
        return std::unexpected(other.error());
      }
      frame.local = *other;
      frame.phase = EmissionPhase::BranchOpposite;
      return DescendBranch(first, *other,
                           frame.request.branch == ConditionalBranch::True
                               ? ConditionalBranch::False
                               : ConditionalBranch::True,
                           !frame.request.jump_on_null);
    }
    if (const auto* unary = std::get_if<BoundUnaryExpression>(&payload);
        unary != nullptr && unary->operation == BoundUnaryOperation::LogicalNot) {
      frame.request.expression = unary->operand;
      frame.request.branch = frame.request.branch == ConditionalBranch::True
                                 ? ConditionalBranch::False
                                 : ConditionalBranch::True;
      continue;
    }
    if (const auto* truth = std::get_if<BoundTruthTestExpression>(&payload); truth != nullptr) {
      const bool operand_matches =
          (frame.request.branch == ConditionalBranch::True) != truth->negated;
      const bool operand_true = operand_matches ? truth->expected == BoundTruthValue::True
                                                : truth->expected != BoundTruthValue::True;
      frame.request.expression = truth->operand;
      frame.request.branch = operand_true ? ConditionalBranch::True : ConditionalBranch::False;
      frame.request.jump_on_null = !operand_matches;
      continue;
    }
    if (const auto* alias = std::get_if<BoundAliasReferenceExpression>(&payload);
        alias != nullptr) {
      frame.request.expression = alias->target;
      continue;
    }
    if (const auto* comparison = std::get_if<BoundComparisonExpression>(&payload);
        comparison != nullptr) {
      return BeginComparisonBranchEmission(frame, *comparison);
    }
    if (std::holds_alternative<BoundInExpression>(payload)) {
      auto after = self.CreateLabel();
      if (!after.has_value()) {
        return std::unexpected(after.error());
      }
      frame.end = *after;
      frame.phase = EmissionPhase::MembershipBranchResult;
      return DescendMembership(
          id,
          frame.request.branch == ConditionalBranch::True ? AssumeValue(frame.request.target)
                                                          : *after,
          frame.request.branch == ConditionalBranch::False ? AssumeValue(frame.request.target)
                                                           : *after,
          frame.request.jump_on_null ? AssumeValue(frame.request.target) : *after);
    }
    if (leaf != LeafKind::None) {
      return EmitLeafBranch(frame, leaf);
    }
    frame.phase = EmissionPhase::BranchValue;
    auto home = self.Home(id);
    if (!home.has_value()) {
      return std::unexpected(home.error());
    }
    frame.request.output = *home;
    return DescendValue(id, *home, ValueDestination::Preferred);
  }
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::BeginMembershipEmission(EmissionFrame& frame) {
  const auto id = frame.request.expression;
  const auto& membership = std::get<BoundInExpression>(self.Expression(id).payload);
  if (!membership.query.has_value() && membership.values.empty()) {
    return CompleteEmission(std::unexpected(
        self.InternalFailure("membership expression has no values or register block")));
  }
  auto block = self.ArgumentBlock(id);
  if (!block.has_value()) {
    return std::unexpected(block.error());
  }
  auto& targets = AssumeValue(frame.request.membership);
  if (membership.negated) {
    std::swap(targets.matched, targets.missing);
  }
  frame.first_argument = *block;
  frame.value_register = RegisterId{block->value() + 1U};
  frame.null_register = RegisterId{block->value() + 2U};
  auto collation = self.CollationSymbol(membership.collation);
  if (!collation.has_value()) {
    return std::unexpected(collation.error());
  }
  frame.collation = *collation;
  if (membership.query.has_value()) {
    const BoundQueryId query_id = *membership.query;
    const BoundSelect* owner = self.QueryOwner();
    if (owner == nullptr || query_id.value() == 0U ||
        query_id.value() > self.statement_.query_frames.size()) {
      return CompleteEmission(
          std::unexpected(self.InternalFailure("membership subquery has invalid query ownership")));
    }
    const bool correlated = !owner->query(query_id).captures.empty();
    auto created = self.ConvertProgramResult(
        AssumeValue(self.builder_)
            .AddRelation(OrderingRecordDescriptor{
                .field_count = 1,
                .key_field_count = 1,
                .key_columns = {{.collation = frame.collation}},
                .relation_purpose = correlated ? RelationPurpose::ScopedMembership
                                               : RelationPurpose::ReusableMembership,
                .track_nulls = targets.missing != targets.unknown,
            }),
        "unable to add subquery membership relation");
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    frame.relation = *created;
    frame.close_membership_relation = correlated;
    if (correlated) {
      if (auto opened = self.Append(OpenRelationInstruction{.relation = *created});
          !opened.has_value()) {
        return std::unexpected(opened.error());
      }
      if (auto populated = self.statement_.query_frames[query_id.value() - 1U]->EmitMembershipQuery(
              self, *created, membership.affinity);
          !populated.has_value()) {
        return std::unexpected(populated.error());
      }
      if (auto sealed = self.Append(SealRelationInstruction{.relation = *created});
          !sealed.has_value()) {
        return std::unexpected(sealed.error());
      }
    } else {
      auto ready = self.CreateLabel();
      if (!ready.has_value()) {
        return std::unexpected(ready.error());
      }
      auto checked = self.ConvertProgramResult(
          AssumeValue(self.builder_).EmitCheckRelationMembership(*created, *ready),
          "unable to emit lazy subquery membership readiness");
      if (!checked.has_value()) {
        return std::unexpected(checked.error());
      }
      if (auto populated = self.statement_.query_frames[query_id.value() - 1U]->EmitMembershipQuery(
              self, *created, membership.affinity);
          !populated.has_value()) {
        return std::unexpected(populated.error());
      }
      if (auto sealed = self.Append(SealRelationInstruction{.relation = *created});
          !sealed.has_value()) {
        return std::unexpected(sealed.error());
      }
      if (auto bound = self.BindLabel(*ready); !bound.has_value()) {
        return std::unexpected(bound.error());
      }
    }
    frame.phase = EmissionPhase::MembershipOperand;
    return DescendValue(membership.operand, frame.first_argument, ValueDestination::Fixed,
                        ConstantFactoring::Disabled);
  }
  const bool reusable =
      membership.rhs_is_constant && membership.values.size() > kMaximumLinearMembershipTerms;
  if (reusable) {
    auto created =
        self.ConvertProgramResult(AssumeValue(self.builder_)
                                      .AddRelation(OrderingRecordDescriptor{
                                          .field_count = 1,
                                          .key_field_count = 1,
                                          .key_columns = {{.collation = frame.collation}},
                                          .relation_purpose = RelationPurpose::ReusableMembership,
                                          .track_nulls = targets.missing != targets.unknown,
                                      }),
                                  "unable to add reusable membership relation");
    if (!created.has_value()) {
      return std::unexpected(created.error());
    }
    frame.relation = *created;
    auto ready = self.CreateLabel();
    if (!ready.has_value()) {
      return std::unexpected(ready.error());
    }
    frame.end = *ready;
    auto checked = self.ConvertProgramResult(
        AssumeValue(self.builder_).EmitCheckRelationMembership(*created, *ready),
        "unable to emit lazy membership readiness");
    if (!checked.has_value()) {
      return std::unexpected(checked.error());
    }
    frame.phase = EmissionPhase::MembershipBuildValue;
    return NextMembershipBuild(frame, membership);
  }
  auto comparison = self.Home(id);
  if (!comparison.has_value()) {
    return std::unexpected(comparison.error());
  }
  frame.request.output = *comparison;
  frame.phase = EmissionPhase::MembershipOperand;
  return DescendValue(membership.operand, frame.first_argument, ValueDestination::Fixed,
                      ConstantFactoring::Disabled);
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::NextMembershipBuild(EmissionFrame& frame,
                                                     const BoundInExpression& membership) {
  if (frame.next_argument < membership.values.size()) {
    return DescendValue(membership.values[frame.next_argument], frame.value_register);
  }
  if (auto sealed = self.Append(SealRelationInstruction{.relation = AssumeValue(frame.relation)});
      !sealed.has_value()) {
    return std::unexpected(sealed.error());
  }
  if (auto bound = self.BindLabel(AssumeValue(frame.end)); !bound.has_value()) {
    return std::unexpected(bound.error());
  }
  frame.phase = EmissionPhase::MembershipOperand;
  return DescendValue(membership.operand, frame.first_argument, ValueDestination::Fixed,
                      ConstantFactoring::Disabled);
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::NextLinearMembership(EmissionFrame& frame,
                                                      const BoundInExpression& membership) {
  if (frame.next_argument < membership.values.size()) {
    return DescendValue(membership.values[frame.next_argument], frame.value_register,
                        ValueDestination::Preferred);
  }
  const auto& targets = AssumeValue(frame.request.membership);
  if (targets.missing != targets.unknown) {
    if (auto absent = self.EmitJumpIf(frame.null_register, JumpCondition::IfNull, targets.unknown);
        !absent.has_value()) {
      return std::unexpected(absent.error());
    }
  }
  return CompleteEmission(self.EmitJump(targets.missing));
}

PlanLowerer::ExpressionLowering::EmissionStepResult PlanLowerer::ExpressionLowering::EmitLeafBranch(
    EmissionFrame& frame, LeafKind leaf) {
  auto value = self.Home(frame.request.expression);
  if (!value.has_value()) {
    return std::unexpected(value.error());
  }
  if (auto emitted = EmitClassifiedLeaf(leaf, frame.request.expression, *value);
      !emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  return CompleteEmission(EmitRegisterBranch(*value, AssumeValue(frame.request.target),
                                             frame.request.branch, frame.request.jump_on_null));
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::BeginComparisonBranchEmission(
    EmissionFrame& frame, const BoundComparisonExpression& comparison) {
  const auto id = frame.request.expression;
  auto output = self.Home(id);
  if (!output.has_value()) {
    return std::unexpected(output.error());
  }
  frame.request.output = *output;
  const bool null_equal =
      comparison.comparison == SqlComparison::Is || comparison.comparison == SqlComparison::IsNot;
  const bool left_query = ExpressionHasSubqueryFlag(comparison.left);
  const bool right_query = ExpressionHasSubqueryFlag(comparison.right);
  if (null_equal || !ExpressionHasSubqueryFlag(id) || (!left_query && !right_query)) {
    frame.phase = EmissionPhase::ComparisonLeft;
    return DescendPreferred(comparison.left);
  }
  const bool right_first = left_query && !right_query && ExpressionMayBeNull(comparison.right);
  frame.right_first = right_first;
  const auto first = right_first ? comparison.right : comparison.left;
  frame.other = right_first ? comparison.left : comparison.right;
  auto first_home = self.Home(first);
  if (!first_home.has_value()) {
    return std::unexpected(first_home.error());
  }
  frame.first_argument = *first_home;
  frame.first_null_edge = right_first || (right_query && ExpressionMayBeNull(comparison.left));
  frame.phase = EmissionPhase::BranchComparisonFirst;
  return DescendValue(first, frame.first_argument, ValueDestination::Preferred);
}

PlanLowerer::ExpressionLowering::EmissionStepResult PlanLowerer::ExpressionLowering::ResumeEmission(
    EmissionFrame& frame, std::optional<RegisterId> child_value) {
  const auto id = frame.request.expression;
  const auto output = frame.request.output;
  const auto& payload = self.Expression(id).payload;
  switch (frame.phase) {
    case EmissionPhase::ReachedOnceValue: {
      if (auto bound = self.BindLabel(AssumeValue(frame.end)); !bound.has_value()) {
        return std::unexpected(bound.error());
      }
      if (frame.request.destination == ValueDestination::Preferred) {
        return CompleteValueEmission(AssumeValue(child_value));
      }
      return CompleteValueEmission(
          output,
          self.Append(CopyInstruction{.input = AssumeValue(child_value), .output = output}));
    }
    case EmissionPhase::UnaryOperand: {
      const auto& unary = std::get<BoundUnaryExpression>(payload);
      return unary.operation == BoundUnaryOperation::Positive
                 ? CompleteValueEmission(AssumeValue(child_value))
                 : CompleteValueEmission(output, self.Append(UnaryInstruction{
                                                     .operation = ToUnaryOperation(unary.operation),
                                                     .input = AssumeValue(child_value),
                                                     .output = output}));
    }
    case EmissionPhase::GeneralUnaryOperand: {
      return CompleteValueEmission(
          output, EmitBinaryResult(BinaryOperation::Subtract,
                                   {frame.first_argument, AssumeValue(child_value)}, output));
    }
    case EmissionPhase::CastOperand: {
      const auto& cast = std::get<BoundCastExpression>(payload);
      return CompleteValueEmission(output, self.Append(CastInstruction{
                                               .input = AssumeValue(child_value),
                                               .target = cast.target,
                                               .output = output,
                                           }));
    }
    case EmissionPhase::AffinityOperand: {
      const auto& aff = std::get<BoundAffinityExpression>(payload);
      const RegisterId src = AssumeValue(child_value);
      if (aff.affinity == TypeAffinity::Real) {
        if (const auto applied =
                self.Append(RealStorageAffinityInstruction{.input = src, .output = output});
            !applied.has_value()) {
          return CompleteValueEmission(output, applied);
        }
      } else if (aff.affinity != TypeAffinity::None && aff.affinity != TypeAffinity::Blob) {
        if (const auto applied = self.Append(
                ApplyAffinityInstruction{.input = src, .affinity = aff.affinity, .output = output});
            !applied.has_value()) {
          return CompleteValueEmission(output, applied);
        }
      } else if (src != output) {
        if (const auto copied = self.Append(CopyInstruction{.input = src, .output = output});
            !copied.has_value()) {
          return CompleteValueEmission(output, copied);
        }
      }
      if (aff.check_strict) {
        const CatalogSnapshot* catalog =
            self.bound_select_ != nullptr
                ? self.bound_select_->catalog()
                : (self.bound_update_ != nullptr
                       ? self.bound_update_->catalog()
                       : (self.bound_delete_ != nullptr
                              ? self.bound_delete_->catalog()
                              : (self.bound_insert_ != nullptr ? self.bound_insert_->catalog()
                                                               : nullptr)));
        if (catalog != nullptr && aff.catalog_table.value < catalog->tables().size()) {
          const CatalogTable& tbl = catalog->table(aff.catalog_table);
          if (aff.catalog_column.value < tbl.columns.size()) {
            const CatalogColumn& col = tbl.columns[aff.catalog_column.value];
            if (col.declared_type.has_value()) {
              if (const auto checked =
                      self.EmitStrictColumnCheck(output, *col.declared_type, tbl.name, col.name,
                                                 /*mark_may_abort=*/self.bound_select_ == nullptr,
                                                 "unable to mark STRICT virtual check may-abort");
                  !checked.has_value()) {
                return CompleteValueEmission(output, checked);
              }
            }
          }
        }
      }
      return CompleteValueEmission(output, {});
    }
    case EmissionPhase::RaiseMessage: {
      const auto& raise = std::get<BoundRaiseExpression>(payload);
      BytecodeConflictAction action = BytecodeConflictAction::Abort;
      if (raise.action == RaiseAction::Rollback) {
        action = BytecodeConflictAction::Rollback;
      } else if (raise.action == RaiseAction::Fail) {
        action = BytecodeConflictAction::Fail;
      } else if (raise.action == RaiseAction::Ignore) {
        action = BytecodeConflictAction::Ignore;
      }
      return CompleteValueEmission(output, self.Append(RaiseInstruction{
                                               .action = action,
                                               .output = output,
                                               .message = AssumeValue(child_value),
                                           }));
    }
    case EmissionPhase::BetweenOperand: {
      const auto& between = std::get<BoundBetweenExpression>(payload);
      frame.phase = EmissionPhase::BetweenLow;
      return DescendPreferred(between.low);
    }
    case EmissionPhase::BetweenLow: {
      const auto& between = std::get<BoundBetweenExpression>(payload);
      auto low_collation = self.CollationSymbol(between.low_collation);
      if (!low_collation.has_value()) {
        return std::unexpected(low_collation.error());
      }
      if (auto emitted = self.Append(CompareInstruction{
              .comparison = SqlComparison::GreaterEqual,
              .affinity = between.low_affinity,
              .collation = *low_collation,
              .left = frame.first_argument,
              .right = AssumeValue(child_value),
              .output = frame.value_register,
          });
          !emitted.has_value()) {
        return std::unexpected(emitted.error());
      }
      frame.phase = EmissionPhase::BetweenHigh;
      return DescendPreferred(between.high);
    }
    case EmissionPhase::BetweenHigh: {
      const auto& between = std::get<BoundBetweenExpression>(payload);
      auto high_collation = self.CollationSymbol(between.high_collation);
      if (!high_collation.has_value()) {
        return std::unexpected(high_collation.error());
      }
      if (auto emitted = self.Append(CompareInstruction{
              .comparison = SqlComparison::LessEqual,
              .affinity = between.high_affinity,
              .collation = *high_collation,
              .left = frame.first_argument,
              .right = AssumeValue(child_value),
              .output = frame.null_register,
          });
          !emitted.has_value()) {
        return std::unexpected(emitted.error());
      }
      if (auto combined = EmitBinaryResult(BinaryOperation::LogicalAnd,
                                           {frame.value_register, frame.null_register}, output);
          !combined.has_value()) {
        return std::unexpected(combined.error());
      }
      if (between.negated) {
        if (auto inverted = self.Append(UnaryInstruction{
                .operation = UnaryOperation::LogicalNot,
                .input = output,
                .output = output,
            });
            !inverted.has_value()) {
          return std::unexpected(inverted.error());
        }
      }
      return CompleteValueEmission(output);
    }
    case EmissionPhase::CaseBase: {
      return NextCaseEmission(frame, std::get<BoundCaseExpression>(payload));
    }
    case EmissionPhase::CaseWhen: {
      const auto& case_expr = std::get<BoundCaseExpression>(payload);
      const auto& branch = case_expr.branches[frame.next_argument];
      auto collation = self.CollationSymbol(branch.collation);
      if (!collation.has_value()) {
        return std::unexpected(collation.error());
      }
      if (auto compared = self.Append(CompareInstruction{
              .comparison = SqlComparison::Equal,
              .affinity = branch.affinity,
              .collation = *collation,
              .left = frame.first_argument,
              .right = AssumeValue(child_value),
              .output = frame.value_register,
          });
          !compared.has_value()) {
        return std::unexpected(compared.error());
      }
      if (auto branched = EmitRegisterBranch(frame.value_register, AssumeValue(frame.next),
                                             ConditionalBranch::False, true);
          !branched.has_value()) {
        return std::unexpected(branched.error());
      }
      frame.phase = EmissionPhase::CaseThen;
      return DescendValue(branch.then, output);
    }
    case EmissionPhase::CaseThen: {
      if (auto finished = FinishConditionalArm(AssumeValue(frame.end), AssumeValue(frame.next));
          !finished.has_value()) {
        return std::unexpected(finished.error());
      }
      ++frame.next_argument;
      return NextCaseEmission(frame, std::get<BoundCaseExpression>(payload));
    }
    case EmissionPhase::CaseElse: {
      return CompleteValueEmission(AssumeValue(child_value),
                                   self.BindLabel(AssumeValue(frame.end)));
    }
    case EmissionPhase::BinaryLeft: {
      const auto& binary = std::get<BoundBinaryExpression>(payload);
      frame.first_argument = AssumeValue(child_value);
      frame.phase = EmissionPhase::BinaryRight;
      return DescendPreferred(binary.right);
    }
    case EmissionPhase::BinaryRight: {
      const auto& binary = std::get<BoundBinaryExpression>(payload);
      return CompleteValueEmission(
          output, EmitBinaryResult(ToBinaryOperation(binary.operation),
                                   {frame.first_argument, AssumeValue(child_value)}, output));
    }
    case EmissionPhase::LogicalCoercion:
      return CompleteValueEmission(output, EmitLogicalCoercion(AssumeValue(child_value), output));
    case EmissionPhase::QueryLogicalFirst: {
      const auto& binary = std::get<BoundBinaryExpression>(payload);
      const auto second = frame.right_first ? binary.left : binary.right;
      frame.first_argument = AssumeValue(child_value);
      const auto condition = binary.operation == BoundBinaryOperation::LogicalOr
                                 ? JumpCondition::IfTrue
                                 : JumpCondition::IfFalse;
      if (auto jumped =
              self.EmitJumpIf(frame.first_argument, condition, AssumeValue(frame.skipped));
          !jumped.has_value()) {
        return std::unexpected(jumped.error());
      }
      frame.phase = EmissionPhase::QueryLogicalSecond;
      return DescendPreferred(second);
    }
    case EmissionPhase::QueryLogicalSecond:
      return FinishQueryLogicalEmission(frame, AssumeValue(child_value));
    case EmissionPhase::ScalarArgument:
      ++frame.next_argument;
      return NextScalarArgument(frame, std::get<BoundScalarCallExpression>(payload));
    case EmissionPhase::CoalesceArgument: {
      const auto& coalesce = std::get<BoundCoalesceExpression>(payload);
      ++frame.next_argument;
      if (frame.next_argument == coalesce.arguments.size()) {
        return CompleteValueEmission(AssumeValue(child_value),
                                     self.BindLabel(AssumeValue(frame.end)));
      }
      if (auto jumped = self.EmitJumpIf(AssumeValue(child_value), JumpCondition::IfNotNull,
                                        AssumeValue(frame.end));
          !jumped.has_value()) {
        return std::unexpected(jumped.error());
      }
      return DescendValue(coalesce.arguments[frame.next_argument], output);
    }
    case EmissionPhase::ConditionalTest: {
      const auto& conditional = std::get<BoundConditionalExpression>(payload);
      frame.phase = EmissionPhase::ConditionalValue;
      return DescendValue(conditional.arguments[frame.next_argument * 2U + 1U], output);
    }
    case EmissionPhase::ConditionalValue:
      if (auto finished = FinishConditionalArm(AssumeValue(frame.end), AssumeValue(frame.next));
          !finished.has_value()) {
        return std::unexpected(finished.error());
      }
      ++frame.next_argument;
      return NextConditionalEmission(frame, std::get<BoundConditionalExpression>(payload));
    case EmissionPhase::ConditionalDefault:
      return CompleteValueEmission(AssumeValue(child_value),
                                   self.BindLabel(AssumeValue(frame.end)));
    case EmissionPhase::BranchValue:
      return CompleteEmission(EmitRegisterBranch(AssumeValue(child_value),
                                                 AssumeValue(frame.request.target),
                                                 frame.request.branch, frame.request.jump_on_null));
    case EmissionPhase::BranchSecond:
      frame.phase = EmissionPhase::BranchComplete;
      return DescendBranch(frame.other, AssumeValue(frame.request.target), frame.request.branch,
                           frame.request.jump_on_null);
    case EmissionPhase::BranchOpposite:
      frame.phase = EmissionPhase::BranchBindLocal;
      return DescendBranch(frame.other, AssumeValue(frame.request.target), frame.request.branch,
                           frame.request.jump_on_null);
    case EmissionPhase::BranchBindLocal:
      return CompleteEmission(self.BindLabel(AssumeValue(frame.local)));
    case EmissionPhase::BranchComplete:
      return CompleteEmission();
    case EmissionPhase::ComparisonLeft: {
      const auto& comparison = std::get<BoundComparisonExpression>(payload);
      frame.first_argument = AssumeValue(child_value);
      frame.phase = EmissionPhase::ComparisonRight;
      return DescendPreferred(comparison.right);
    }
    case EmissionPhase::ComparisonRight:
      if (auto compared =
              EmitComparisonResult(std::get<BoundComparisonExpression>(payload),
                                   {frame.first_argument, AssumeValue(child_value)}, output);
          !compared.has_value()) {
        return std::unexpected(compared.error());
      }
      return frame.request.target.has_value()
                 ? CompleteEmission(EmitRegisterBranch(output, AssumeValue(frame.request.target),
                                                       frame.request.branch,
                                                       frame.request.jump_on_null))
                 : CompleteValueEmission(output);
    case EmissionPhase::TruthOperand:
      return CompleteValueEmission(
          output, FinishTruthTest(AssumeValue(child_value),
                                  std::get<BoundTruthTestExpression>(payload), output));
    case EmissionPhase::BranchComparisonFirst:
      frame.first_argument = AssumeValue(child_value);
      if (frame.first_null_edge) {
        if (frame.request.jump_on_null) {
          if (auto skipped = self.EmitJumpIf(frame.first_argument, JumpCondition::IfNull,
                                             AssumeValue(frame.request.target));
              !skipped.has_value()) {
            return std::unexpected(skipped.error());
          }
        } else {
          auto fallthrough = self.CreateLabel();
          if (!fallthrough.has_value()) {
            return std::unexpected(fallthrough.error());
          }
          frame.local = *fallthrough;
          if (auto skipped =
                  self.EmitJumpIf(frame.first_argument, JumpCondition::IfNull, *fallthrough);
              !skipped.has_value()) {
            return std::unexpected(skipped.error());
          }
        }
      }
      frame.phase = EmissionPhase::BranchComparisonSecond;
      return DescendPreferred(frame.other);
    case EmissionPhase::BranchComparisonSecond: {
      const std::array operands = frame.right_first
                                      ? std::array{AssumeValue(child_value), frame.first_argument}
                                      : std::array{frame.first_argument, AssumeValue(child_value)};
      if (auto compared =
              EmitComparisonResult(std::get<BoundComparisonExpression>(payload), operands, output);
          !compared.has_value()) {
        return std::unexpected(compared.error());
      }
      if (auto jumped = EmitRegisterBranch(output, AssumeValue(frame.request.target),
                                           frame.request.branch, frame.request.jump_on_null);
          !jumped.has_value()) {
        return std::unexpected(jumped.error());
      }
      return frame.local.has_value() ? CompleteEmission(self.BindLabel(AssumeValue(frame.local)))
                                     : CompleteEmission();
    }
    case EmissionPhase::MembershipBuildValue:
    case EmissionPhase::MembershipOperand:
    case EmissionPhase::MembershipLinearValue:
    case EmissionPhase::MembershipValueResult:
    case EmissionPhase::MembershipBranchResult:
      return ResumeMembershipEmission(frame, payload, child_value);
    case EmissionPhase::Enter:
      return CompleteEmission(
          std::unexpected(self.InternalFailure("emission continuation has no parent operation")));
  }
  return CompleteEmission(
      std::unexpected(self.InternalFailure("emission continuation phase is invalid")));
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::ResumeMembershipEmission(EmissionFrame& frame,
                                                          const BoundExpressionPayload& payload,
                                                          std::optional<RegisterId> child_value) {
  const auto output = frame.request.output;
  switch (frame.phase) {
    case EmissionPhase::MembershipBuildValue: {
      const auto& membership = std::get<BoundInExpression>(payload);
      const RegisterId value = AssumeValue(child_value);
      const auto affinity =
          membership.affinity == TypeAffinity::Real ? TypeAffinity::Numeric : membership.affinity;
      if (affinity != TypeAffinity::None && affinity != TypeAffinity::Blob) {
        if (auto applied = self.Append(
                ApplyAffinityInstruction{.input = value, .affinity = affinity, .output = value});
            !applied.has_value()) {
          return std::unexpected(applied.error());
        }
      }
      auto inserted = self.CreateLabel();
      if (!inserted.has_value()) {
        return std::unexpected(inserted.error());
      }
      auto insertion = self.ConvertProgramResult(
          AssumeValue(self.builder_)
              .EmitInsertRelation(AssumeValue(frame.relation), value, 1,
                                  RelationInsertMode::KeepExisting, *inserted),
          "unable to emit membership key insertion");
      if (!insertion.has_value()) {
        return std::unexpected(insertion.error());
      }
      if (auto bound = self.BindLabel(*inserted); !bound.has_value()) {
        return std::unexpected(bound.error());
      }
      ++frame.next_argument;
      return NextMembershipBuild(frame, membership);
    }
    case EmissionPhase::MembershipOperand: {
      frame.first_argument = AssumeValue(child_value);
      const auto& membership = std::get<BoundInExpression>(payload);
      const auto& targets = AssumeValue(frame.request.membership);
      if (frame.relation.has_value()) {
        if (membership.query.has_value()) {
          if (membership.affinity != TypeAffinity::None &&
              membership.affinity != TypeAffinity::Blob) {
            if (auto applied = self.Append(ApplyAffinityInstruction{
                    .input = frame.first_argument,
                    .affinity = membership.affinity,
                    .output = frame.first_argument,
                });
                !applied.has_value()) {
              return std::unexpected(applied.error());
            }
          }
        }
        if (frame.close_membership_relation) {
          auto local_matched = self.CreateLabel();
          auto local_missing = self.CreateLabel();
          if (!local_matched.has_value()) {
            return std::unexpected(local_matched.error());
          }
          if (!local_missing.has_value()) {
            return std::unexpected(local_missing.error());
          }
          Label local_unknown = *local_missing;
          if (targets.missing != targets.unknown) {
            auto created_unknown = self.CreateLabel();
            if (!created_unknown.has_value()) {
              return std::unexpected(created_unknown.error());
            }
            local_unknown = *created_unknown;
          }
          auto probe = self.ConvertProgramResult(
              AssumeValue(self.builder_)
                  .EmitProbeRelationMembership(AssumeValue(frame.relation), frame.first_argument,
                                               *local_matched, *local_missing, local_unknown),
              "unable to emit correlated membership probe");
          if (!probe.has_value()) {
            return std::unexpected(probe.error());
          }
          const auto emit_close_jump = [&](Label local, Label target) -> LoweringResult<void> {
            if (auto bound = self.BindLabel(local); !bound.has_value()) {
              return bound;
            }
            if (auto closed =
                    self.Append(CloseRelationInstruction{.relation = AssumeValue(frame.relation)});
                !closed.has_value()) {
              return closed;
            }
            return self.EmitJump(target);
          };
          if (auto done = emit_close_jump(*local_matched, targets.matched); !done.has_value()) {
            return std::unexpected(done.error());
          }
          if (auto done = emit_close_jump(*local_missing, targets.missing); !done.has_value()) {
            return std::unexpected(done.error());
          }
          if (targets.missing != targets.unknown) {
            if (auto done = emit_close_jump(local_unknown, targets.unknown); !done.has_value()) {
              return std::unexpected(done.error());
            }
          }
          return CompleteEmission();
        }
        auto probe = self.ConvertProgramResult(
            AssumeValue(self.builder_)
                .EmitProbeRelationMembership(AssumeValue(frame.relation), frame.first_argument,
                                             targets.matched, targets.missing, targets.unknown),
            "unable to emit borrowed membership probe");
        if (!probe.has_value()) {
          return std::unexpected(probe.error());
        }
        return CompleteEmission();
      }
      if (targets.missing != targets.unknown) {
        if (auto initialized =
                self.Append(BinaryInstruction{.operation = BinaryOperation::BitwiseAnd,
                                              .left = frame.first_argument,
                                              .right = frame.first_argument,
                                              .output = frame.null_register});
            !initialized.has_value()) {
          return std::unexpected(initialized.error());
        }
      }
      frame.phase = EmissionPhase::MembershipLinearValue;
      return NextLinearMembership(frame, std::get<BoundInExpression>(payload));
    }
    case EmissionPhase::MembershipLinearValue: {
      const auto& membership = std::get<BoundInExpression>(payload);
      const auto& targets = AssumeValue(frame.request.membership);
      const RegisterId value = AssumeValue(child_value);
      if (targets.missing != targets.unknown) {
        if (auto accumulated =
                self.Append(BinaryInstruction{.operation = BinaryOperation::BitwiseAnd,
                                              .left = frame.null_register,
                                              .right = value,
                                              .output = frame.null_register});
            !accumulated.has_value()) {
          return std::unexpected(accumulated.error());
        }
      }
      if (auto compared = self.Append(CompareInstruction{.comparison = SqlComparison::Equal,
                                                         .affinity = membership.affinity,
                                                         .collation = frame.collation,
                                                         .left = frame.first_argument,
                                                         .right = value,
                                                         .output = output});
          !compared.has_value()) {
        return std::unexpected(compared.error());
      }
      if (auto found = self.EmitJumpIf(output, JumpCondition::IfTrue, targets.matched);
          !found.has_value()) {
        return std::unexpected(found.error());
      }
      ++frame.next_argument;
      return NextLinearMembership(frame, membership);
    }
    case EmissionPhase::MembershipValueResult:
      return FinishMembershipValue(frame);
    case EmissionPhase::MembershipBranchResult:
      return CompleteEmission(self.BindLabel(AssumeValue(frame.end)));
    default:
      break;
  }
  return CompleteEmission(
      std::unexpected(self.InternalFailure("emission continuation phase is invalid")));
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::FinishMembershipValue(EmissionFrame& frame) {
  const std::array results{std::pair{AssumeValue(frame.next), frame.one},
                           std::pair{AssumeValue(frame.skipped), frame.zero},
                           std::pair{AssumeValue(frame.local), frame.null}};
  for (const auto& [target, constant] : results) {
    if (auto bound = self.BindLabel(target); !bound.has_value()) {
      return std::unexpected(bound.error());
    }
    if (auto loaded = self.Append(
            LoadConstantInstruction{.constant = constant, .output = frame.request.output});
        !loaded.has_value()) {
      return std::unexpected(loaded.error());
    }
    if (auto completed = self.EmitJump(AssumeValue(frame.end)); !completed.has_value()) {
      return std::unexpected(completed.error());
    }
  }
  return CompleteValueEmission(frame.request.output, self.BindLabel(AssumeValue(frame.end)));
}

PlanLowerer::ExpressionLowering::EmissionStepResult
PlanLowerer::ExpressionLowering::FinishQueryLogicalEmission(EmissionFrame& frame,
                                                            RegisterId second) {
  const auto& binary =
      std::get<BoundBinaryExpression>(self.Expression(frame.request.expression).payload);
  const std::array operands = frame.right_first ? std::array{second, frame.first_argument}
                                                : std::array{frame.first_argument, second};
  if (auto combined =
          EmitBinaryResult(ToBinaryOperation(binary.operation), operands, frame.request.output);
      !combined.has_value()) {
    return std::unexpected(combined.error());
  }
  if (auto jumped = self.EmitJump(AssumeValue(frame.end)); !jumped.has_value()) {
    return std::unexpected(jumped.error());
  }
  if (auto bound = self.BindLabel(AssumeValue(frame.skipped)); !bound.has_value()) {
    return std::unexpected(bound.error());
  }
  if (auto coerced = EmitLogicalCoercion(frame.first_argument, frame.request.output);
      !coerced.has_value()) {
    return std::unexpected(coerced.error());
  }
  return CompleteValueEmission(frame.request.output, self.BindLabel(AssumeValue(frame.end)));
}

LoweringResult<void> PlanLowerer::EmitExpression(BoundExpressionId id, RegisterId destination) {
  return ExpressionLowering{*this}.EmitExpression(id, destination);
}

LoweringResult<RegisterId> PlanLowerer::EmitExpressionAtHome(BoundExpressionId id) {
  auto home = Home(id);
  if (!home.has_value()) {
    return std::unexpected(home.error());
  }
  if (auto emitted = EmitExpression(id, *home); !emitted.has_value()) {
    return std::unexpected(emitted.error());
  }
  return *home;
}

LoweringResult<void> PlanLowerer::EmitConditionalBranch(BoundExpressionId id, Label target,
                                                        ConditionalBranch branch,
                                                        bool jump_on_null) {
  return ExpressionLowering{*this}.EmitConditionalBranch(id, target, branch, jump_on_null);
}

}  // namespace modern_sqlite::lowering_detail
