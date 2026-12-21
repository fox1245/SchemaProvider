#pragma once
// OpenAI Conversations HTTP endpoints:
//   * POST   /v1/conversations                         — create a conversation
//   * GET    /v1/conversations/{id}                    — retrieve a conversation
//   * POST   /v1/conversations/{id}                    — update conversation metadata
//   * DELETE /v1/conversations/{id}                    — delete a conversation
//   * POST   /v1/conversations/{id}/items              — append items to a conversation
//   * GET    /v1/conversations/{id}/items/{item_id}    — retrieve a conversation item
//   * GET    /v1/conversations/{id}/items              — list conversation items
//   * DELETE /v1/conversations/{id}/items/{item_id}    — delete a conversation item (returns Conversation)
// Dispatched via `runtime::Client::prepare(...)` / `complete(...)` / `start(...)`.
#include "codecs/endpoint.h"
#include "core/value.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace sp::reason { struct Reason; }
namespace sp::conversations {
struct Conversation {
  std::string origin, id;
  std::optional<std::uint64_t> created_at{};
  std::shared_ptr<const json::Document> metadata{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Item {
  std::string origin, id;
  std::string type{}, role{}, status{};
  std::shared_ptr<const json::Document> raw{};
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Page {
  std::vector<Item> items;
  std::string first_id{}, last_id{}, next{};
  bool has_more = false;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
struct Deleted {
  std::string id;
  bool deleted = false;
  AttemptEvidence attempt{};
  std::vector<RawWire> raw_events{};
};
using ConversationOutcome = std::variant<Conversation, Failure>;
using ItemOutcome = std::variant<Item, Failure>;
using PageOutcome = std::variant<Page, Failure>;
using DeleteOutcome = std::variant<Deleted, Failure>;

struct Create {
  std::vector<std::pair<std::string, std::string>> metadata{};
  std::vector<std::shared_ptr<const json::Document>> items{};
};
struct Get {
  std::string id;
};
struct Update {
  std::string id;
  std::vector<std::pair<std::string, std::string>> metadata{};
};
struct Delete {
  std::string id;
};
struct CreateItems {
  std::string conversation_id;
  std::vector<std::shared_ptr<const json::Document>> items{};
  std::vector<std::string> include{};
};
struct GetItem {
  std::string conversation_id, item_id;
  std::vector<std::string> include{};
};
struct ListItems {
  std::string conversation_id;
  std::optional<std::uint32_t> limit{};
  std::string after{};
  std::string order{};
  std::vector<std::string> include{};
};
struct DeleteItem {
  std::string conversation_id, item_id;
};

using Encoded = endpoints::Encoded;
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Create&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Get&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Update&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const Delete&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const CreateItems&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const GetItem&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const ListItems&);
std::variant<Encoded, Error> encode(const descriptor::ValidatedDescriptor&, const DeleteItem&);

std::string_view operation(const Create&) noexcept;
std::string_view operation(const Get&) noexcept;
std::string_view operation(const Update&) noexcept;
std::string_view operation(const Delete&) noexcept;
std::string_view operation(const CreateItems&) noexcept;
std::string_view operation(const GetItem&) noexcept;
std::string_view operation(const ListItems&) noexcept;
std::string_view operation(const DeleteItem&) noexcept;

using Close = endpoints::Close;
class Codec final : public endpoints::Codec {
 public:
  enum class Kind : std::uint8_t { Conversation, Item, Items, Deleted };
  Codec(const descriptor::ValidatedDescriptor&, Accumulator&, Kind, std::string subject, SemanticLimits = {});
  bool buffered(std::string_view body, Close close) override;
 private:
  bool fail(ErrorKind, const reason::Reason&);
  bool emit(const Event&);
  const descriptor::ValidatedDescriptor& descriptor_;
  Accumulator& accumulator_;
  Kind kind_;
  std::string subject_;
  SemanticLimits limits_;
};
ConversationOutcome typed_conversation(const sp::Outcome&);
ItemOutcome typed_item(const sp::Outcome&);
PageOutcome typed_page(const sp::Outcome&);
DeleteOutcome typed_deleted(const sp::Outcome&);
}  // namespace sp::conversations
