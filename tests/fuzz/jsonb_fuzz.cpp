#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "binary_formats_fuzz.hpp"
#include "modern_sqlite/base/bytes.hpp"
#include "modern_sqlite/runtime/sql_value.hpp"
#include "modern_sqlite/session/write_session.hpp"
#include "modern_sqlite/text/text.hpp"

namespace modern_sqlite::fuzz {
namespace {

constexpr std::size_t kMaximumInputBytes = std::size_t{64} * 1024U;
constexpr std::size_t kMaximumRows = 64U;

void RunBound(WriteSession& session, std::string_view sql, const SqlValue& param) {
  auto prep = session.Prepare(Utf8View{sql});
  if (!prep.has_value() || !prep->statement.has_value()) {
    return;
  }
  WriteStatement& stmt = *prep->statement;
  if (!stmt.Bind(1U, param).has_value()) {
    [[maybe_unused]] const Status fin = stmt.Finalize();
    return;
  }
  for (std::size_t row = 0U; row < kMaximumRows; ++row) {
    const auto step = stmt.Step();
    if (!step.has_value() || *step == WriteStep::Done) {
      break;
    }
  }
  [[maybe_unused]] const Status fin = stmt.Finalize();
}

}  // namespace

void RunJsonbFuzzInput(std::span<const std::uint8_t> input) {
  if (input.size() > kMaximumInputBytes) {
    return;
  }
  static std::unique_ptr<WriteSession> session = []() -> std::unique_ptr<WriteSession> {
    auto opened = WriteSession::Open(":memory:");
    if (!opened.has_value()) {
      return nullptr;
    }
    return std::make_unique<WriteSession>(std::move(*opened));
  }();
  if (session == nullptr) {
    return;
  }

  // 1. Exercise binary JSONB decoder, validators, path extractor, mutators, and TVFs.
  ByteBuffer blob_buf = input.empty()
                            ? ByteBuffer{}
                            : ByteBuffer::CopyOf(ByteView{
                                  reinterpret_cast<const std::byte*>(input.data()), input.size()});
  const SqlValue blob_val = SqlValue::Blob(std::move(blob_buf));
  RunBound(*session, "SELECT json_valid(?1, 15), json_type(?1), json(?1);", blob_val);
  RunBound(*session, "SELECT json_extract(?1, '$.a'), json_extract(?1, '$[0]');", blob_val);
  RunBound(*session, "SELECT jsonb_set(?1, '$.x', 1), jsonb_remove(?1, '$.a');", blob_val);
  RunBound(*session, "SELECT jsonb_patch(?1, '{\"k\":[1,2]}');", blob_val);
  RunBound(*session, "SELECT count(*) FROM json_each(?1);", blob_val);
  RunBound(*session, "SELECT count(*) FROM json_tree(?1);", blob_val);

  // 2. Exercise text JSON1 / JSON5 / streaming json_extract / jsonb encoder.
  std::string text = input.empty()
                         ? std::string{}
                         : std::string(reinterpret_cast<const char*>(input.data()), input.size());
  const SqlValue text_val = SqlValue::Text(std::move(text));
  RunBound(*session, "SELECT json_valid(?1, 15), jsonb(?1), json_extract(?1, '$.a');", text_val);
  RunBound(*session, "SELECT json_type(?1), json_error_position(?1);", text_val);
}

}  // namespace modern_sqlite::fuzz
