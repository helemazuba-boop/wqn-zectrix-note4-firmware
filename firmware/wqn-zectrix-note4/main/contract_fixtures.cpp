#include "contract_fixtures.h"

#include <cstring>
#include <string>

#include "ai_session.h"
#include "cJSON.h"
#include "device_protocol/v3.h"
#include "device_protocol/problem_study.h"
#include "device_protocol/word_edition.h"
#include "device_protocol/word_study.h"
#include "esp_log.h"
#include "note_app.h"
#include "opencode_client.h"
#include "power/rtc_timekeep.h"
#include "problem_app.h"
#include "problem_pack.h"
#include "services/server_error_codes.h"
#include "sse_chunk.h"
#include "time_app.h"
#include "ui/markdown_layout.h"
#include "ui/ui_gates_selftest.h"
#include "word_app.h"
#include "wqn_api.h"
#include "wqn_api_stream_internal.h"

namespace {

constexpr char kTag[] = "wqn_contract";

const char kV3Bootstrap[] = R"json({
  "ok": true,
  "request_id": "req_bootstrap_0001",
  "server_time_ms": 1784426400000,
  "data": {
    "device_id": "22222222-2222-4222-8222-222222222222",
    "config_revision": 7,
    "sync_cursor": 42,
    "media_protocols": {
      "ai_sse": "v2-streaming",
      "flash": "wqn-flash-v2"
    }
  }
})json";

const char kV3Sync[] = R"json({
  "ok": true,
  "request_id": "req_sync_000000001",
  "server_time_ms": 1784426400000,
  "data": {
    "config_revision": 7,
    "sync_cursor": 43,
    "configuration": { "auto_sync_interval_minutes": 60 },
    "summaries": {
      "due_problem_ids": ["33333333-3333-4333-8333-333333333333"],
      "todo_count": 2,
      "word_due_count": 5,
      "word_mistake_count": 4
    },
    "content_manifest": [
      { "kind": "problems", "revision": 12, "cursor": "problems:12" },
      { "kind": "todos", "revision": 0, "cursor": "todos:0" },
      { "kind": "words", "revision": 17 },
      { "kind": "word_packs", "revision": 9, "cursor": "word_packs:9" },
      { "kind": "note_packs", "revision": 0, "cursor": "note_packs:0" },
      { "kind": "problem_packs", "revision": 0, "cursor": "problem_packs:0" }
    ]
  }
})json";

const char kV3UnsafeCounter[] = R"json({
  "ok": true,
  "request_id": "req_bootstrap_0002",
  "server_time_ms": 1784426400000,
  "data": {
    "device_id": "22222222-2222-4222-8222-222222222222",
    "config_revision": 9007199254740992,
    "sync_cursor": 42,
    "media_protocols": {
      "ai_sse": "v2-streaming",
      "flash": "wqn-flash-v2"
    }
  }
})json";

const char kV3Error[] = R"json({
  "ok": false,
  "request_id": "req_sync_000000002",
  "error": {
    "code": "TEMPORARILY_UNAVAILABLE",
    "retryable": true,
    "retry_after_ms": 10000
  }
})json";

const char kWordSessionV1[] = R"json({
  "ok": true,
  "request_id": "req_word_session_0001",
  "server_time_ms": 1784512800000,
  "data": {
    "session_id": "22222222-2222-4222-8222-222222222222",
    "domain": "word",
    "mode": "random",
    "purpose": "study",
    "ordering": "guided_random_v1",
    "candidate_policy_version": "guided_random_v1",
    "seed": "seed_contract_001",
    "scope": {
      "deck_ids": ["11111111-1111-4111-8111-111111111111"],
      "include_mastered": false
    },
    "optional_count": 20,
    "next_sequence": 0,
    "progress_revision": 17,
    "snapshot": [{
      "deck_id": "11111111-1111-4111-8111-111111111111",
      "content_revision": 9,
      "pack_revision": 9,
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    }],
    "items": [{
      "item_id": "33333333-3333-4333-8333-333333333333",
      "deck_id": "11111111-1111-4111-8111-111111111111",
      "ordinal": 0
    }],
    "cursor": "1",
    "has_more": false
  }
})json";

const char kWordCandidatePageV1[] = R"json({
  "ok": true,
  "request_id": "req_word_candidates_0001",
  "server_time_ms": 1784512800000,
  "data": {
    "session_id": "22222222-2222-4222-8222-222222222222",
    "ordering": "guided_random_v1",
    "candidate_policy_version": "guided_random_v1",
    "seed": "seed_contract_001",
    "snapshot": [{
      "deck_id": "11111111-1111-4111-8111-111111111111",
      "content_revision": 9,
      "pack_revision": 9,
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    }],
    "progress_revision": 17,
    "cursor": "32",
    "next_cursor": "33",
    "items": [{
      "item_id": "44444444-4444-4444-8444-444444444444",
      "deck_id": "11111111-1111-4111-8111-111111111111",
      "ordinal": 32
    }],
    "has_more": true
  }
})json";

const char kWordObservationV1[] = R"json({
  "ok": true,
  "request_id": "req_word_observe_0001",
  "server_time_ms": 1784512801000,
  "data": {
    "observation_id": "44444444-4444-4444-8444-444444444444",
    "session_id": "22222222-2222-4222-8222-222222222222",
    "sequence": 0,
    "item_id": "33333333-3333-4333-8333-333333333333",
    "action": "unknown",
    "progress": {
      "status": "learning",
      "due_at": "2026-07-20T03:20:00.000Z",
      "reviewed_count": 1,
      "known_count": 0,
      "unknown_count": 1
    },
    "projection_applied": true,
    "replayed": false
  }
})json";

const char kWordManifestV1[] = R"json({
  "ok": true,
  "request_id": "req_word_manifest_001",
  "server_time_ms": 1784512802000,
  "data": {
    "cursor": "17",
    "has_more": false,
    "decks": [{
      "deck_id": "11111111-1111-4111-8111-111111111111",
      "title": "WQN 预设词库",
      "change_sequence": 17,
      "content_revision": 9,
      "deleted": false,
      "pack": {
        "pack_id": "55555555-5555-4555-8555-555555555555",
        "pack_revision": 9,
        "schema_version": 2,
        "format": "jsonl",
        "compression": "zlib",
        "entry_count": 1,
        "byte_size": 512,
        "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "download_url": "/api/esp32/v3/words/packs/55555555-5555-4555-8555-555555555555"
      }
    }]
  }
})json";

const char kWordManifestUnsafeCursorV1[] = R"json({
  "ok": true,
  "request_id": "req_word_manifest_002",
  "server_time_ms": 1784512802000,
  "data": {"cursor":"9007199254740992","has_more":false,"decks":[]}
})json";

const char kProblemManifestV1[] = R"json({
  "ok": true,
  "request_id": "req_problem_manifest_01",
  "server_time_ms": 1784512800000,
  "data": {
    "cursor": "2",
    "has_more": false,
    "problem_sets": [
      {
        "problem_set_id": "11111111-1111-4111-8111-111111111111",
        "name": "圆锥曲线专项",
        "is_smart": false,
        "deleted": false,
        "pack": {
          "pack_id": "11111111-1111-4111-8111-111111111111",
          "pack_revision": 1784512700,
          "schema_version": 1,
          "format": "jsonl",
          "compression": "zlib",
          "entry_count": 12,
          "byte_size": 20480,
          "sha256": "9e00e194c412bff778bfd1235b3b2b25a4f7f8b1d3ef1c72fca11d21b36d1e05",
          "download_url": "https://example.com/api/esp32/v3/problems/packs/11111111-1111-4111-8111-111111111111"
        }
      },
      {
        "problem_set_id": "22222222-2222-4222-8222-222222222222",
        "name": "全部错题",
        "is_smart": true,
        "deleted": false,
        "pack": {
          "pack_id": "22222222-2222-4222-8222-222222222222",
          "pack_revision": 1784512750,
          "schema_version": 1,
          "format": "jsonl",
          "compression": "zlib",
          "entry_count": 48,
          "byte_size": 96031,
          "sha256": "1b1f4d9c22cf8d0b6cf6a52ad4a3f2e8809d15b9a7f96ff2f4bf1cf3a2b4c6d8",
          "download_url": "https://example.com/api/esp32/v3/problems/packs/22222222-2222-4222-8222-222222222222"
        }
      }
    ]
  }
})json";

const char kProblemObservationV1[] = R"json({
  "ok": true,
  "request_id": "req_problem_observe_01",
  "server_time_ms": 1784512801000,
  "data": {
    "observation_id": "44444444-4444-4444-8444-444444444444",
    "problem_id": "33333333-3333-4333-8333-333333333333",
    "action": "correct",
    "status": "mastered",
    "schedule": {
      "next_review_at": "2026-07-31T16:00:00+00:00",
      "interval_days": 3,
      "ease_factor": 2.6,
      "repetition_number": 2
    },
    "projection_applied": true,
    "replayed": false
  }
})json";

const char kProblemObservationSkipV1[] = R"json({
  "ok": true,
  "request_id": "req_problem_observe_02",
  "server_time_ms": 1784512802000,
  "data": {
    "observation_id": "55555555-5555-4555-8555-555555555555",
    "problem_id": "33333333-3333-4333-8333-333333333333",
    "action": "skip",
    "status": "needs_review",
    "schedule": null,
    "projection_applied": false,
    "replayed": false
  }
})json";

const char kProblemObservationBadActionV1[] = R"json({
  "ok": true,
  "request_id": "req_problem_observe_03",
  "server_time_ms": 1784512803000,
  "data": {
    "observation_id": "55555555-5555-4555-8555-555555555555",
    "problem_id": "33333333-3333-4333-8333-333333333333",
    "action": "partially_correct",
    "status": "needs_review",
    "schedule": null,
    "projection_applied": false,
    "replayed": false
  }
})json";

// One pack JSONL record (contracts/problem-study-v1 fixtures/valid/pack-row).
const char kProblemPackRowV1[] = R"json({
  "problem_id": "33333333-3333-4333-8333-333333333333",
  "title": "生物遗传综合题",
  "content_text": "某二倍体植物的花色由两对等位基因控制，请回答下列问题。",
  "parts": [
    {
      "index": 1,
      "label": "选择",
      "type": "single_choice",
      "full_marks": 6,
      "content_text": "该植物花色遗传遵循的规律是？",
      "answer_text": "B",
      "choices": [
        { "id": "A", "text": "基因的分离定律" },
        { "id": "B", "text": "基因的自由组合定律" },
        { "id": "C", "text": "伴性遗传" },
        { "id": "D", "text": "细胞质遗传" }
      ]
    },
    {
      "index": 2,
      "label": "填空",
      "type": "fill_blank",
      "full_marks": 4,
      "content_text": "F2 中白花植株的基因型共有____种。",
      "answer_text": "5"
    },
    {
      "index": 3,
      "label": "简答",
      "type": "essay",
      "full_marks": 10,
      "content_text": "请用遗传图解说明 F1 自交得到 F2 的过程。",
      "answer_text": ""
    }
  ],
  "source": { "type": "textbook", "label": "人教版必修二" },
  "status": "wrong",
  "is_optional": false,
  "image_ids": [
    "9e00e194c412bff778bfd1235b3b2b25a4f7f8b1d3ef1c72fca11d21b36d1e05"
  ],
  "gray4_image_ids": [null],
  "solution_image_ids": [
    "1b1f4d9c22cf8d0b6cf6a52ad4a3f2e8809d15b9a7f96ff2f4bf1cf3a2b4c6d8"
  ],
  "solution_gray4_image_ids": [null]
})json";

const char kV3ClaimStart[] = R"json({
  "ok": true,
  "request_id": "req_claim_start_0001",
  "server_time_ms": 1784426400000,
  "data": {
    "claim_id": "11111111-1111-4111-8111-111111111111",
    "display_code": "31415926",
    "expires_at_ms": 1784427000000,
    "poll_interval_ms": 3000
  }
})json";

const char kV3ClaimPending[] = R"json({
  "ok": true,
  "request_id": "req_claim_poll_0000",
  "server_time_ms": 1784426401000,
  "data": {
    "status": "pending",
    "poll_interval_ms": 3000
  }
})json";

const char kV3ClaimApproved[] = R"json({
  "ok": true,
  "request_id": "req_claim_poll_0001",
  "server_time_ms": 1784426403000,
  "data": {
    "status": "approved",
    "sealed_credential": {
      "server_public_key": "BBDnMwKxCsA1KvHzI0dBZKXH8nHx3oWyBzF9owKtZcV2e3ixYp0yb6M8SQrtQmReGkE_bjHgJxQkj7nJlFJvVn0",
      "salt": "ERERERERQRGBEREREREREQ",
      "iv": "IiIiIiIiIiIiIiIi",
      "ciphertext": "MzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMzMz"
    }
  }
})json";

const char kPollPaired[] = R"json({
  "success": true,
  "data": {
    "status": "paired",
    "access_token": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
  },
  "timestamp": "2026-05-10T12:00:00.000Z"
})json";

const char kPollNoPending[] = R"json({
  "success": true,
  "data": { "status": "no_pending" },
  "timestamp": "2026-05-10T12:00:00.000Z"
})json";

const char kPollAlreadyPaired[] = R"json({
  "success": true,
  "data": {
    "status": "already_paired",
    "device_name": "ZecTrix_Note4",
    "message": "Device is already paired. Unpair from the web before requesting a new token."
  },
  "timestamp": "2026-05-10T12:00:00.000Z"
})json";

const char kTodoList[] = R"json({
  "success": true,
  "data": {
    "todos": [
      {
        "id": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
        "title": "Earlier review",
        "status": "pending",
        "priority": "normal",
        "due_at": "2026-06-01T08:00:00.000Z",
        "reminder_at": null,
        "subject_name": "English",
        "updated_at": "2026-06-01T00:00:00.000Z"
      },
      {
        "id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
        "title": "Review algebra",
        "status": "pending",
        "priority": "normal",
        "due_at": "2026-06-02T12:00:00.000Z",
        "reminder_at": null,
        "subject_name": "Math",
        "updated_at": "2026-06-01T00:00:00.000Z",
        "ignored_future_field": true
      }
    ],
    "previous_cursor": "prev-window",
    "next_cursor": "next-window",
    "has_earlier": true,
    "has_later": true,
    "has_more": true,
    "total": 2,
    "selected_todo_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
    "selected_index": 1,
    "server_time": "2026-06-01T00:00:00.000Z"
  }
})json";

const char kTodoComplete[] = R"json({
  "success": true,
  "data": {
    "todo": {
      "id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
      "title": "Review algebra",
      "status": "completed",
      "completed_at": "2026-06-01T00:00:00.000Z"
    }
  }
})json";

const char kTodoListWithoutSelection[] = R"json({
  "success": true,
  "data": {
    "todos": [
      {
        "id": "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
        "title": "Earlier review",
        "status": "pending",
        "due_at": "2026-06-01T08:00:00.000Z",
        "updated_at": "2026-06-01T00:00:00.000Z"
      },
      {
        "id": "cccccccc-cccc-4ccc-8ccc-cccccccccccc",
        "title": "Future nearest",
        "status": "pending",
        "due_at": "2026-06-01T10:30:00.000Z",
        "updated_at": "2026-06-01T00:00:00.000Z"
      },
      {
        "id": "dddddddd-dddd-4ddd-8ddd-dddddddddddd",
        "title": "Future later",
        "status": "pending",
        "due_at": "2026-06-01T18:00:00.000Z",
        "updated_at": "2026-06-01T00:00:00.000Z"
      }
    ],
    "total": 3,
    "server_time": "2026-06-01T10:00:00.000Z"
  }
})json";

const char kAiTodoActions[] = R"json({
  "success": true,
  "data": {
    "transcript": "Add a todo",
    "reply_text": "Done",
    "conversation_id": "conversation-id",
    "latency_ms": 123,
    "actions": [
      {
        "type": "todo_created",
        "todo_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
        "title": "Review algebra",
        "status": "pending",
        "due_at": "2026-06-02T12:00:00.000Z",
        "reminder_at": null,
        "unknown": "ignored"
      },
      {
        "type": "todo_status_updated",
        "todo_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
        "title": "Review algebra",
        "status": "completed"
      },
      {
        "type": "todo_status_updated",
        "todo_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
        "title": "Review algebra",
        "status": "pending"
      },
      {
        "type": "todo_status_updated",
        "todo_id": "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
        "title": "Review algebra",
        "status": "cancelled"
      },
      {
        "type": "future_action",
        "title": "Ignored but parsed"
      }
    ]
  }
})json";

const char kAiWordActions[] = R"json({
  "success": true,
  "data": {
    "transcript": "Review confirm",
    "reply_text": "Recorded",
    "conversation_id": "conversation-id",
    "actions": [
      {
        "type": "word_review_recorded",
        "word_id": "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee",
        "word": "confirm",
        "status": "learning",
        "outcome": "unknown",
        "due_at": "2026-06-06T00:00:00.000Z"
      },
      {
        "type": "word_added_to_mistakes",
        "word_id": "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee",
        "word": "confirm",
        "problem_set_id": "99999999-9999-4999-8999-999999999999",
        "problem_id": "88888888-8888-4888-8888-888888888888",
        "title": "confirm"
      },
      {
        "type": "word_deck_created",
        "deck_id": "dddddddd-dddd-4ddd-8ddd-dddddddddddd",
        "title": "My Words"
      },
      {
        "type": "word_added_to_deck",
        "deck_id": "dddddddd-dddd-4ddd-8ddd-dddddddddddd",
        "word_id": "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee",
        "word": "confirm",
        "title": "confirm"
      },
      {
        "type": "future_word_action",
        "word": "ignored"
      }
    ]
  }
})json";

const char kUnauthorizedError[] = R"json({
  "error": "invalid token",
  "status": 401,
  "timestamp": "2026-05-10T12:00:00.000Z"
})json";

class JsonDocument {
public:
    explicit JsonDocument(const char* payload) : root_(cJSON_Parse(payload)) {}
    ~JsonDocument() { cJSON_Delete(root_); }

    cJSON* root() const { return root_; }
    bool ok() const { return root_ != nullptr; }

private:
    cJSON* root_ = nullptr;
};

bool Require(bool condition, const char* message)
{
    if (!condition) {
        ESP_LOGE(kTag, "fixture check failed: %s", message);
    }
    return condition;
}

bool CheckSuccess(cJSON* root)
{
    const cJSON* success = cJSON_GetObjectItemCaseSensitive(root, "success");
    return cJSON_IsBool(success) && cJSON_IsTrue(success);
}

bool CheckPollPaired()
{
    JsonDocument document(kPollPaired);
    if (!Require(document.ok(), "poll paired parses")) {
        return false;
    }

    cJSON* data = cJSON_GetObjectItemCaseSensitive(document.root(), "data");
    cJSON* status = cJSON_GetObjectItemCaseSensitive(data, "status");
    cJSON* token = cJSON_GetObjectItemCaseSensitive(data, "access_token");

    return Require(CheckSuccess(document.root()), "poll paired success") &&
           Require(cJSON_IsString(status) && std::strcmp(status->valuestring, "paired") == 0, "poll paired status") &&
           Require(cJSON_IsString(token) && std::strlen(token->valuestring) == 64, "poll paired token");
}

bool CheckPollNoPending()
{
    JsonDocument document(kPollNoPending);
    if (!Require(document.ok(), "poll no_pending parses")) {
        return false;
    }

    cJSON* data = cJSON_GetObjectItemCaseSensitive(document.root(), "data");
    cJSON* status = cJSON_GetObjectItemCaseSensitive(data, "status");

    return Require(CheckSuccess(document.root()), "poll no_pending success") &&
           Require(cJSON_IsString(status) && std::strcmp(status->valuestring, "no_pending") == 0, "poll no_pending status");
}

bool CheckPollAlreadyPaired()
{
    JsonDocument document(kPollAlreadyPaired);
    if (!Require(document.ok(), "poll already_paired parses")) {
        return false;
    }

    cJSON* data = cJSON_GetObjectItemCaseSensitive(document.root(), "data");
    cJSON* status = cJSON_GetObjectItemCaseSensitive(data, "status");
    cJSON* token = cJSON_GetObjectItemCaseSensitive(data, "access_token");

    return Require(CheckSuccess(document.root()), "poll already_paired success") &&
           Require(cJSON_IsString(status) && std::strcmp(status->valuestring, "already_paired") == 0, "poll already_paired status") &&
           Require(token == nullptr || cJSON_IsNull(token), "poll already_paired must not echo access_token");
}

bool CheckTodoList()
{
    wqn::WqnTodoListPage page;
    const esp_err_t result = wqn::ParseTodoListResponse(kTodoList, &page);
    wqn::WqnTodoListPage fallback_page;
    const esp_err_t fallback_result = wqn::ParseTodoListResponse(kTodoListWithoutSelection, &fallback_page);
    return Require(result == ESP_OK, "todo list parse result") &&
           Require(page.todos.size() == 2, "todo list count") &&
           Require(page.total == 2, "todo list total") &&
           Require(page.previous_cursor == "prev-window", "todo previous cursor") &&
           Require(page.next_cursor == "next-window", "todo next cursor") &&
           Require(page.has_earlier, "todo has earlier") &&
           Require(page.has_later, "todo has later") &&
           Require(page.has_more, "todo has more") &&
           Require(page.selected_todo_id == "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "todo selected id") &&
           Require(page.selected_index == 1, "todo selected index") &&
           Require(page.todos[1].id == "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "todo id") &&
           Require(page.todos[1].title == "Review algebra", "todo title") &&
           Require(page.todos[1].status == "pending", "todo pending status") &&
           Require(page.todos[1].due_at == "2026-06-02T12:00:00.000Z", "todo due_at") &&
           Require(page.todos[1].subject_name == "Math", "todo subject") &&
           Require(fallback_result == ESP_OK, "todo fallback parse result") &&
           Require(fallback_page.selected_index == 1, "todo fallback nearest index") &&
           Require(fallback_page.todos[1].id == "cccccccc-cccc-4ccc-8ccc-cccccccccccc", "todo fallback nearest id");
}

bool CheckTodoComplete()
{
    wqn::WqnTodoItem todo;
    const esp_err_t result = wqn::ParseTodoCompleteResponse(kTodoComplete, &todo);
    return Require(result == ESP_OK, "todo complete parse result") &&
           Require(todo.id == "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "todo complete id") &&
           Require(todo.status == "completed", "todo complete status") &&
           Require(todo.completed_at == "2026-06-01T00:00:00.000Z", "todo completed_at");
}

bool CheckAiTodoActions()
{
    wqn::WqnAiChatResponse response;
    const esp_err_t result = wqn::ParseAiChatResponseBody(kAiTodoActions, &response);
    return Require(result == ESP_OK, "AI todo action parse result") &&
           Require(response.transcript == "Add a todo", "AI transcript") &&
           Require(response.reply_text == "Done", "AI reply_text") &&
           Require(response.actions.size() == 5, "AI action count") &&
           Require(response.actions[0].type == "todo_created", "AI create action type") &&
           Require(response.actions[0].todo_id == "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", "AI todo_id") &&
           Require(response.actions[0].status == "pending", "AI todo pending status") &&
           Require(response.actions[0].due_at == "2026-06-02T12:00:00.000Z", "AI due_at") &&
           Require(response.actions[1].type == "todo_status_updated", "AI update action type") &&
           Require(response.actions[1].status == "completed", "AI completed status") &&
           Require(response.actions[2].status == "pending", "AI restored status") &&
           Require(response.actions[3].status == "cancelled", "AI cancelled status") &&
           Require(response.actions[4].type == "future_action", "AI unknown action preserved");
}

bool CheckAiWordActions()
{
    wqn::WqnAiChatResponse response;
    const esp_err_t result = wqn::ParseAiChatResponseBody(kAiWordActions, &response);
    return Require(result == ESP_OK, "AI word action parse result") &&
           Require(response.transcript == "Review confirm", "AI word transcript") &&
           Require(response.reply_text == "Recorded", "AI word reply_text") &&
           Require(response.actions.size() == 5, "AI word action count") &&
           Require(response.actions[0].type == "word_review_recorded", "AI word review action type") &&
           Require(response.actions[0].word_id == "eeeeeeee-eeee-4eee-8eee-eeeeeeeeeeee", "AI word id") &&
           Require(response.actions[0].word == "confirm", "AI word value") &&
           Require(response.actions[0].outcome == "unknown", "AI word outcome") &&
           Require(response.actions[1].type == "word_added_to_mistakes", "AI word mistakes type") &&
           Require(response.actions[1].problem_set_id == "99999999-9999-4999-8999-999999999999", "AI word problem set") &&
           Require(response.actions[2].type == "word_deck_created", "AI word deck created") &&
           Require(response.actions[2].deck_id == "dddddddd-dddd-4ddd-8ddd-dddddddddddd", "AI word deck id") &&
           Require(response.actions[3].type == "word_added_to_deck", "AI word added to deck") &&
           Require(response.actions[4].type == "future_word_action", "AI unknown word action preserved");
}

bool CheckUnauthorizedError()
{
    JsonDocument document(kUnauthorizedError);
    if (!Require(document.ok(), "error parses")) {
        return false;
    }

    cJSON* error = cJSON_GetObjectItemCaseSensitive(document.root(), "error");
    cJSON* status = cJSON_GetObjectItemCaseSensitive(document.root(), "status");

    return Require(cJSON_IsString(error), "error message") &&
           Require(cJSON_IsNumber(status) && status->valueint == 401, "error status");
}

bool CheckV3ControlContract()
{
    wqn::protocol::v3::RequestMetadata metadata;
    metadata.request_id = "req_claim_start_0001";
    metadata.boot_id = "boot_contract_0001";
    metadata.firmware_version = "0.1.0-contract";
    metadata.config_revision = 99;
    metadata.sync_cursor = 88;
    std::string request_body;
    if (!Require(
            wqn::protocol::v3::BuildClaimStartRequest(
                metadata,
                "AABBCCDDEEFF",
                std::string(86, 'A'),
                &request_body) == ESP_OK,
            "v3 claim start request build")) {
        return false;
    }
    JsonDocument claim_request(request_body.c_str());
    if (!Require(claim_request.ok(), "v3 claim start request parses") ||
        !Require(
            cJSON_GetObjectItemCaseSensitive(
                claim_request.root(), "config_revision") == nullptr,
            "v3 claim request omits config revision") ||
        !Require(
            cJSON_GetObjectItemCaseSensitive(
                claim_request.root(), "sync_cursor") == nullptr,
            "v3 claim request omits sync cursor")) {
        return false;
    }

    wqn::protocol::v3::ClaimStartData claim_start;
    wqn::protocol::v3::Error error;
    if (!Require(
            wqn::protocol::v3::ParseClaimStartResponse(
                kV3ClaimStart,
                "req_claim_start_0001",
                &claim_start,
                &error) == ESP_OK,
            "v3 claim start parse") ||
        !Require(claim_start.display_code == "31415926", "v3 claim code") ||
        !Require(claim_start.poll_interval_ms == 3000, "v3 claim poll interval")) {
        return false;
    }

    wqn::protocol::v3::ClaimPollData claim_poll;
    if (!Require(
            wqn::protocol::v3::ParseClaimPollResponse(
                kV3ClaimPending,
                "req_claim_poll_0000",
                &claim_poll,
                &error) == ESP_OK,
            "v3 claim pending parse") ||
        !Require(
            claim_poll.status == wqn::protocol::v3::ClaimStatus::kPending,
            "v3 claim pending status") ||
        !Require(claim_poll.poll_interval_ms == 3000, "v3 pending interval")) {
        return false;
    }
    if (!Require(
            wqn::protocol::v3::ParseClaimPollResponse(
                kV3ClaimApproved,
                "req_claim_poll_0001",
                &claim_poll,
                &error) == ESP_OK,
            "v3 claim approved parse") ||
        !Require(
            claim_poll.status == wqn::protocol::v3::ClaimStatus::kApproved,
            "v3 claim approved status") ||
        !Require(
            !claim_poll.sealed_credential.ciphertext.empty(),
            "v3 claim sealed credential")) {
        return false;
    }

    wqn::protocol::v3::BootstrapData bootstrap;
    if (!Require(
            wqn::protocol::v3::ParseBootstrapResponse(
                kV3Bootstrap, "req_bootstrap_0001", &bootstrap, &error) == ESP_OK,
            "v3 bootstrap parse") ||
        !Require(bootstrap.config_revision == 7, "v3 bootstrap revision") ||
        !Require(bootstrap.sync_cursor == 42, "v3 bootstrap cursor")) {
        return false;
    }

    wqn::protocol::v3::BootstrapData unsafe_counter;
    if (!Require(
            wqn::protocol::v3::ParseBootstrapResponse(
                kV3UnsafeCounter,
                "req_bootstrap_0002",
                &unsafe_counter,
                &error) == ESP_ERR_INVALID_RESPONSE,
            "v3 rejects counters above JSON safe integer")) {
        return false;
    }
    metadata.config_revision = wqn::protocol::v3::kMaxSafeJsonInteger + 1;
    if (!Require(
            wqn::protocol::v3::BuildBootstrapRequest(metadata, &request_body) ==
                ESP_ERR_INVALID_ARG,
            "v3 refuses unsafe request counters")) {
        return false;
    }

    metadata.config_revision = 99;
    metadata.sync_cursor = 88;
    if (!Require(
            wqn::protocol::v3::BuildSyncRequest(metadata, 15, &request_body) ==
                ESP_OK,
            "v3 sync request reports local interval")) {
        return false;
    }
    JsonDocument sync_request(request_body.c_str());
    cJSON* sync_configuration = cJSON_GetObjectItemCaseSensitive(
        sync_request.root(), "configuration");
    cJSON* sync_interval = cJSON_GetObjectItemCaseSensitive(
        sync_configuration, "auto_sync_interval_minutes");
    if (!Require(sync_request.ok(), "v3 sync request parses") ||
        !Require(cJSON_IsNumber(sync_interval) && sync_interval->valueint == 15,
                 "v3 sync request interval value") ||
        !Require(
            wqn::protocol::v3::BuildSyncRequest(metadata, 10, &request_body) ==
                ESP_ERR_INVALID_ARG,
            "v3 sync request rejects unsupported interval")) {
        return false;
    }

    wqn::protocol::v3::SyncData sync;
    if (!Require(
            wqn::protocol::v3::ParseSyncResponse(
                kV3Sync, "req_sync_000000001", &sync, &error) == ESP_OK,
            "v3 sync parse") ||
        !Require(sync.due_problem_ids.size() == 1, "v3 sync due count") ||
        !Require(sync.todo_count == 2, "v3 sync todo count") ||
        !Require(sync.word_due_count == 5, "v3 sync word count") ||
        !Require(sync.word_mistake_count == 4, "v3 sync mistake count") ||
        !Require(sync.content_targets.size() == 6, "v3 sync content target count") ||
        !Require(sync.content_targets[1].revision == 0, "v3 sync accepts zero revision") ||
        !Require(sync.content_targets[2].cursor.empty(), "v3 sync accepts missing cursor") ||
        !Require(sync.content_targets[4].revision == 0, "v3 sync accepts empty note domain") ||
        !Require(sync.content_targets[5].revision == 0, "v3 sync accepts empty problem domain")) {
        return false;
    }

    // Additive contract: a server that predates the mistakes hint omits the
    // field entirely, and the parser must keep it "unknown" (-1) rather than
    // reject the sync.
    std::string missing_mistake_hint = kV3Sync;
    const size_t mistake_hint_position =
        missing_mistake_hint.find(",\n      \"word_mistake_count\": 4");
    if (!Require(
            mistake_hint_position != std::string::npos,
            "v3 mistake hint fixture mutation")) {
        return false;
    }
    missing_mistake_hint.erase(
        mistake_hint_position, std::strlen(",\n      \"word_mistake_count\": 4"));
    wqn::protocol::v3::SyncData additive_sync;
    if (!Require(
            wqn::protocol::v3::ParseSyncResponse(
                missing_mistake_hint, "req_sync_000000001", &additive_sync, &error) == ESP_OK,
            "v3 sync accepts a missing additive mistake hint") ||
        !Require(
            additive_sync.word_mistake_count == -1,
            "v3 sync missing mistake hint stays unknown")) {
        return false;
    }

    std::string invalid_revision = kV3Sync;
    const size_t revision_position = invalid_revision.find("\"revision\": 0");
    if (!Require(revision_position != std::string::npos, "v3 zero revision fixture mutation")) {
        return false;
    }
    invalid_revision.replace(revision_position, std::strlen("\"revision\": 0"), "\"revision\": -1");
    if (!Require(
            wqn::protocol::v3::ParseSyncResponse(
                invalid_revision, "req_sync_000000001", &sync, &error) ==
                ESP_ERR_INVALID_RESPONSE,
            "v3 sync rejects negative revision")) {
        return false;
    }

    std::string invalid_cursor = kV3Sync;
    const size_t cursor_position = invalid_cursor.find("\"cursor\": \"todos:0\"");
    if (!Require(cursor_position != std::string::npos, "v3 cursor fixture mutation")) {
        return false;
    }
    invalid_cursor.replace(
        cursor_position,
        std::strlen("\"cursor\": \"todos:0\""),
        "\"cursor\": 0");
    if (!Require(
            wqn::protocol::v3::ParseSyncResponse(
                invalid_cursor, "req_sync_000000001", &sync, &error) ==
                ESP_ERR_INVALID_RESPONSE,
            "v3 sync rejects non-string cursor")) {
        return false;
    }

    const esp_err_t error_result = wqn::protocol::v3::ParseSyncResponse(
        kV3Error, "req_sync_000000002", &sync, &error);
    if (!Require(error_result != ESP_OK, "v3 error returns failure") ||
        !Require(error.code == "TEMPORARILY_UNAVAILABLE", "v3 error code") ||
        !Require(error.retryable, "v3 error retryable") ||
        !Require(error.retry_after_ms == 10000, "v3 retry delay")) {
        return false;
    }

    struct ErrorFixture {
        const char* code;
        bool retryable;
        int64_t retry_after_ms;
        wqn::services::ServerErrorClass expected_class;
    };
    constexpr ErrorFixture kErrorFixtures[] = {
        {"UNAUTHORIZED", false, 0, wqn::services::ServerErrorClass::kAuthRequired},
        {"SEQUENCE_GAP", true, 30000, wqn::services::ServerErrorClass::kTransientRetry},
        {"SEQUENCE_ALREADY_APPLIED", false, 0, wqn::services::ServerErrorClass::kSequenceResolved},
        {"SESSION_NOT_ACTIVE", false, 0, wqn::services::ServerErrorClass::kSessionTerminal},
        {"ITEM_NOT_VISIBLE", false, 0, wqn::services::ServerErrorClass::kTombstoneRecoverable},
        {"UPGRADE_REQUIRED", false, 0, wqn::services::ServerErrorClass::kProtocolBlocked},
        {"REQUEST_ID_REUSED", false, 0, wqn::services::ServerErrorClass::kProtocolIntegrity},
    };
    for (const ErrorFixture& fixture : kErrorFixtures) {
        const std::string json =
            std::string("{\"ok\":false,\"request_id\":\"req_error_fixture_01\","
                        "\"error\":{\"code\":\"") +
            fixture.code + "\",\"retryable\":" +
            (fixture.retryable ? "true" : "false") +
            (fixture.retry_after_ms > 0
                 ? ",\"retry_after_ms\":" + std::to_string(fixture.retry_after_ms)
                 : "") +
            "}}";
        const esp_err_t result = wqn::protocol::v3::ParseSyncResponse(
            json, "req_error_fixture_01", &sync, &error);
        if (!Require(result != ESP_OK, "v3 classified error returns failure") ||
            !Require(error.code == fixture.code, "v3 classified error code") ||
            !Require(error.retryable == fixture.retryable, "v3 classified retryable") ||
            !Require(error.retry_after_ms == fixture.retry_after_ms, "v3 classified retry delay") ||
            !Require(
                wqn::services::ClassifyServerErrorCode(error.code) == fixture.expected_class,
                "v3 seven-class error taxonomy")) {
            return false;
        }
    }
    return true;
}

bool CheckWordStudyV1Contract()
{
    namespace words = wqn::protocol::word_study_v1;
    wqn::protocol::v3::Error error;
    words::SessionData session;
    if (!Require(
            words::ParseSessionResponse(
                kWordSessionV1, "req_word_session_0001", &session, &error) == ESP_OK,
            "word-study session fixture") ||
        !Require(session.mode == words::Mode::kRandom, "word-study visible mode") ||
        !Require(
            session.ordering == words::Ordering::kGuidedRandomV1,
            "word-study random ordering") ||
        !Require(
            session.candidate_policy_version == "guided_random_v1",
            "word-study candidate policy") ||
        !Require(session.progress_revision == 17, "word-study progress revision") ||
        !Require(session.snapshot.size() == 1, "word-study snapshot count") ||
        !Require(session.items.size() == 1, "word-study item count")) {
        return false;
    }

    words::CandidatePageData candidate_page;
    if (!Require(
            words::ParseCandidatePageResponse(
                kWordCandidatePageV1,
                "req_word_candidates_0001",
                &candidate_page,
                &error) == ESP_OK,
            "word-study candidate page fixture") ||
        !Require(candidate_page.cursor == "32", "word-study candidate cursor") ||
        !Require(candidate_page.next_cursor == "33", "word-study candidate next cursor") ||
        !Require(candidate_page.items.size() == 1, "word-study candidate count") ||
        !Require(candidate_page.items[0].ordinal == 32, "word-study candidate ordinal") ||
        !Require(candidate_page.has_more, "word-study candidate has more")) {
        return false;
    }

    words::ObservationData observation;
    if (!Require(
            words::ParseObservationResponse(
                kWordObservationV1,
                "req_word_observe_0001",
                &observation,
                &error) == ESP_OK,
            "word-study observation fixture") ||
        !Require(
            observation.action == words::ObservationAction::kUnknown,
            "word-study observation action") ||
        !Require(observation.progress.present, "word-study progress projection") ||
        !Require(observation.projection_applied, "word-study projection applied") ||
        !Require(observation.progress.unknown_count == 1, "word-study unknown count")) {
        return false;
    }

    words::ManifestData manifest;
    if (!Require(
            words::ParseManifestResponse(
                kWordManifestV1,
                "req_word_manifest_001",
                &manifest,
                &error) == ESP_OK,
            "word-study manifest fixture") ||
        !Require(manifest.cursor == 17, "word-study exact manifest cursor") ||
        !Require(manifest.decks.size() == 1, "word-study manifest deck count") ||
        !Require(manifest.decks[0].has_pack, "word-study live pack") ||
        !Require(
            manifest.decks[0].pack.schema_version == 2,
            "word-study pack schema")) {
        return false;
    }

    std::string japanese_manifest = kWordManifestV1;
    const auto cursor_key = japanese_manifest.find("\"cursor\"");
    if (!Require(cursor_key != std::string::npos, "word-study manifest fixture cursor")) {
        return false;
    }
    japanese_manifest.insert(cursor_key, "\"word_language\": \"ja\",");
    const bool japanese_edition = wqn::protocol::word_edition::kJapanese;
    if (!Require(
            words::ParseDeviceManifestResponse(
                japanese_manifest, "req_word_manifest_001", &manifest, &error) ==
                (japanese_edition ? ESP_OK : ESP_ERR_INVALID_RESPONSE),
            "word-study Japanese manifest edition") ||
        !Require(
            words::ParseDeviceManifestResponse(
                kWordManifestV1, "req_word_manifest_001", &manifest, &error) ==
                (japanese_edition ? ESP_ERR_INVALID_RESPONSE : ESP_OK),
            "word-study English legacy manifest edition")) {
        return false;
    }
    if (!Require(
            words::ParseManifestResponse(
                kWordManifestUnsafeCursorV1,
                "req_word_manifest_002",
                &manifest,
                &error) == ESP_ERR_INVALID_RESPONSE,
            "word-study rejects unsafe decimal cursor")) {
        return false;
    }

    wqn::protocol::v3::RequestMetadata metadata;
    metadata.request_id = "req_word_manifest_001";
    metadata.boot_id = "boot_word_study_001";
    metadata.firmware_version = "0.1.0-contract";
    std::string body;
    if (!Require(
            words::BuildManifestRequest(metadata, 17, 20, &body) == ESP_OK,
            "word-study manifest request build") ||
        !Require(
            body.find("\"cursor\":\"17\"") != std::string::npos,
            "word-study cursor encoded exactly") ||
        !Require(
            body.find("word.study.v1") != std::string::npos,
            "word-study capability advertised")) {
        return false;
    }

    // [word-modes-v2] Additive create-session fields. Review takes the whole
    // due queue (no cursor, no quota); intake carries the daily new-word quota;
    // sequential carries the durable library cursor. Unset fields must be
    // omitted entirely so the server keeps its own defaults.
    auto replace_once = [](std::string* value, const std::string& from, const std::string& to) {
        const size_t position = value->find(from);
        if (position == std::string::npos) {
            return false;
        }
        value->replace(position, from.size(), to);
        return true;
    };

    words::CreateSessionRequest create_request;
    create_request.metadata = metadata;
    create_request.metadata.request_id = "req_word_review_0001";
    create_request.mode = words::Mode::kReview;
    create_request.scope.deck_ids = {"11111111-1111-4111-8111-111111111111"};
    create_request.optional_count = 500;
    if (!Require(
            words::BuildCreateSessionRequest(create_request, &body) == ESP_OK,
            "word-study review request build") ||
        !Require(
            body.find("\"mode\":\"review\"") != std::string::npos,
            "word-study review mode encoded") ||
        !Require(
            body.find("start_index") == std::string::npos &&
                body.find("new_word_limit") == std::string::npos &&
                body.find("\"seed\"") == std::string::npos,
            "word-study review omits optional fields")) {
        return false;
    }

    create_request.mode = words::Mode::kIntake;
    create_request.metadata.request_id = "req_word_intake_0001";
    create_request.new_word_limit = 20;
    if (!Require(
            words::BuildCreateSessionRequest(create_request, &body) == ESP_OK,
            "word-study intake request build") ||
        !Require(
            body.find("\"new_word_limit\":20") != std::string::npos,
            "word-study intake quota encoded") ||
        !Require(
            body.find("start_index") == std::string::npos,
            "word-study intake omits start_index")) {
        return false;
    }

    create_request.mode = words::Mode::kSequential;
    create_request.metadata.request_id = "req_word_sequential_0002";
    create_request.new_word_limit = 0;
    create_request.start_index = 1200;
    create_request.scope.include_mastered = true;
    if (!Require(
            words::BuildCreateSessionRequest(create_request, &body) == ESP_OK,
            "word-study sequential cursor request build") ||
        !Require(
            body.find("\"start_index\":1200") != std::string::npos,
            "word-study sequential cursor encoded") ||
        !Require(
            body.find("\"include_mastered\":true") != std::string::npos,
            "word-study sequential includes mastered")) {
        return false;
    }
    // Bounds belong to the contract, not the server: reject locally so a buggy
    // UI cursor cannot produce an ambiguous request.
    create_request.start_index = 1000001;
    if (!Require(
            words::BuildCreateSessionRequest(create_request, &body) ==
                ESP_ERR_INVALID_ARG,
            "word-study rejects start_index beyond bound")) {
        return false;
    }
    create_request.start_index = -1;
    create_request.new_word_limit = 201;
    if (!Require(
            words::BuildCreateSessionRequest(create_request, &body) ==
                ESP_ERR_INVALID_ARG,
            "word-study rejects new_word_limit beyond bound")) {
        return false;
    }

    // Every new mode/ordering pair must survive the response parser: the whole
    // queue semantics are keyed on the returned names.
    const char* session_mode_names[] = {"review", "intake", "shuffle", "mistakes"};
    const char* session_ordering_names[] = {
        "due_queue_v1", "new_intake_v1", "pure_random_v1", "mistake_words_v1"};
    const words::Mode expected_modes[] = {
        words::Mode::kReview,
        words::Mode::kIntake,
        words::Mode::kShuffle,
        words::Mode::kMistakes};
    const words::Ordering expected_orderings[] = {
        words::Ordering::kDueQueueV1,
        words::Ordering::kNewIntakeV1,
        words::Ordering::kPureRandomV1,
        words::Ordering::kMistakeWordsV1};
    for (size_t index = 0; index < 4; ++index) {
        std::string json(kWordSessionV1);
        const std::string mode_value =
            std::string("\"") + session_mode_names[index] + "\"";
        const std::string ordering_value =
            std::string("\"") + session_ordering_names[index] + "\"";
        if (!Require(
                replace_once(&json, "\"mode\": \"random\"", "\"mode\": " + mode_value) &&
                    replace_once(
                        &json,
                        "\"ordering\": \"guided_random_v1\"",
                        "\"ordering\": " + ordering_value) &&
                    replace_once(
                        &json,
                        "\"candidate_policy_version\": \"guided_random_v1\"",
                        "\"candidate_policy_version\": " + ordering_value),
                "word-study mode fixture rewrite")) {
            return false;
        }
        words::SessionData parsed;
        if (!Require(
                words::ParseSessionResponse(
                    json.c_str(), "req_word_session_0001", &parsed, &error) == ESP_OK,
                "word-study mode response parse") ||
            !Require(
                parsed.mode == expected_modes[index] &&
                    parsed.ordering == expected_orderings[index],
                "word-study mode/ordering pair")) {
            return false;
        }
    }
    // A mixed pair is a contract violation, not a fallback: reject it.
    std::string mismatch(kWordSessionV1);
    if (!Require(
            replace_once(&mismatch, "\"mode\": \"random\"", "\"mode\": \"review\"") &&
                words::ParseSessionResponse(
                    mismatch.c_str(), "req_word_session_0001", &session, &error) ==
                    ESP_ERR_INVALID_RESPONSE,
            "word-study rejects mode/ordering mismatch")) {
        return false;
    }

    words::CandidatePageRequest candidate_request;
    candidate_request.metadata = metadata;
    candidate_request.metadata.request_id = "req_word_candidates_0001";
    candidate_request.cursor = "32";
    candidate_request.limit = 64;
    if (!Require(
            words::BuildCandidatePageRequest(candidate_request, &body) == ESP_OK,
            "word-study candidate request build") ||
        !Require(
            body.find("\"cursor\":\"32\"") != std::string::npos,
            "word-study candidate cursor encoded exactly") ||
        !Require(
            body.find("\"limit\":64") != std::string::npos,
            "word-study candidate limit")) {
        return false;
    }

    const char* ids[] = {
        "00000000-0000-4000-8000-000000000001",
        "00000000-0000-4000-8000-000000000002",
        "00000000-0000-4000-8000-000000000003",
        "00000000-0000-4000-8000-000000000004",
        "00000000-0000-4000-8000-000000000005",
        "00000000-0000-4000-8000-000000000006",
        "00000000-0000-4000-8000-000000000007",
    };
    const uint64_t hashes[] = {
        UINT64_C(0x11423e284650d546), UINT64_C(0x11423d284650d393),
        UINT64_C(0x11423c284650d1e0), UINT64_C(0x114243284650ddc5),
        UINT64_C(0x114242284650dc12), UINT64_C(0x114241284650da5f),
        UINT64_C(0x114240284650d8ac),
    };
    for (size_t index = 0; index < 7; ++index) {
        if (!Require(
                words::GuidedRandomHash("seed_contract_001", ids[index]) ==
                    hashes[index],
                "word-study FNV fixture")) {
            return false;
        }
    }

    const int32_t sort_indices[] = {1, 2, 3, 0, 0, 1, 2};
    const uint32_t deck_orders[] = {0, 0, 0, 0, 1, 1, 1};
    const words::CandidateStatus statuses[] = {
        words::CandidateStatus::kLearning,
        words::CandidateStatus::kReview,
        words::CandidateStatus::kNew,
        words::CandidateStatus::kReview,
        words::CandidateStatus::kMastered,
        words::CandidateStatus::kLearning,
        words::CandidateStatus::kNew,
    };
    const int64_t due[] = {0, 1000, -1, 2000, 3000, -1, -1};
    const char* normalized[] = {
        "alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta"};
    std::vector<words::Candidate> candidates;
    for (size_t index = 0; index < 7; ++index) {
        words::Candidate candidate;
        candidate.item_id = ids[index];
        candidate.normalized_word = normalized[index];
        candidate.deck_order = deck_orders[index];
        candidate.sort_index = sort_indices[index];
        candidate.status = statuses[index];
        candidate.due_at_ms = due[index];
        candidates.push_back(candidate);
    }
    words::OrderCandidates(
        &candidates, words::Ordering::kGuidedRandomV1, "seed_contract_001", 1000);
    const size_t expected[] = {0, 5, 1, 2, 6, 3, 4};
    for (size_t index = 0; index < 7; ++index) {
        if (!Require(
                candidates[index].item_id == ids[expected[index]],
                "word-study guided random fixture")) {
            return false;
        }
    }

    // Cloud and firmware must compare the UTF-8 bytes, not JavaScript UTF-16
    // code units. U+E000 (EE 80 80) therefore sorts before U+10000 (F0 90 80
    // 80), even though their UTF-16 ordering would be reversed.
    std::vector<words::Candidate> unicode_candidates(2);
    unicode_candidates[0].item_id = ids[1];
    unicode_candidates[0].normalized_word = "\xEE\x80\x80";
    unicode_candidates[1].item_id = ids[2];
    unicode_candidates[1].normalized_word = "\xF0\x90\x80\x80";
    words::OrderCandidates(
        &unicode_candidates,
        words::Ordering::kLexicographic,
        "seed_contract_001",
        1000);
    if (!Require(
            unicode_candidates[0].item_id == ids[1] &&
                unicode_candidates[1].item_id == ids[2],
            "word-study UTF-8 lexicographic fixture")) {
        return false;
    }
    return true;
}

bool CheckProblemStudyV1Contract()
{
    namespace problems = wqn::protocol::problem_study_v1;
    wqn::protocol::v3::Error error;
    problems::ManifestData manifest;
    if (!Require(
            problems::ParseManifestResponse(
                kProblemManifestV1,
                "req_problem_manifest_01",
                &manifest,
                &error) == ESP_OK,
            "problem-study manifest fixture") ||
        !Require(manifest.cursor == 2, "problem-study manifest cursor") ||
        !Require(!manifest.has_more, "problem-study manifest has_more") ||
        !Require(manifest.problem_sets.size() == 2, "problem-study manifest set count") ||
        !Require(!manifest.problem_sets[0].is_smart, "problem-study manual set") ||
        !Require(manifest.problem_sets[1].is_smart, "problem-study smart set") ||
        !Require(manifest.problem_sets[0].has_pack, "problem-study live pack") ||
        !Require(
            manifest.problem_sets[1].pack.entry_count == 48,
            "problem-study pack entry count") ||
        !Require(
            manifest.problem_sets[0].pack.schema_version == 1,
            "problem-study pack schema")) {
        return false;
    }

    problems::ObservationData observation;
    if (!Require(
            problems::ParseObservationResponse(
                kProblemObservationV1,
                "req_problem_observe_01",
                &observation,
                &error) == ESP_OK,
            "problem-study observation fixture") ||
        !Require(
            observation.action == problems::ReviewAction::kCorrect,
            "problem-study observation action") ||
        !Require(
            observation.status == problems::ProblemStatus::kMastered,
            "problem-study observation status") ||
        !Require(observation.schedule.present, "problem-study schedule projection") ||
        !Require(observation.schedule.interval_days == 3, "problem-study interval") ||
        !Require(observation.schedule.repetition_number == 2, "problem-study repetition") ||
        !Require(observation.projection_applied, "problem-study projection applied") ||
        !Require(!observation.replayed, "problem-study not replayed")) {
        return false;
    }
    if (!Require(
            problems::ParseObservationResponse(
                kProblemObservationSkipV1,
                "req_problem_observe_02",
                &observation,
                &error) == ESP_OK,
            "problem-study skip fixture") ||
        !Require(
            observation.action == problems::ReviewAction::kSkip,
            "problem-study skip action") ||
        !Require(!observation.schedule.present, "problem-study skip null schedule") ||
        !Require(!observation.projection_applied, "problem-study skip no projection")) {
        return false;
    }
    if (!Require(
            problems::ParseObservationResponse(
                kProblemObservationBadActionV1,
                "req_problem_observe_03",
                &observation,
                &error) == ESP_ERR_INVALID_RESPONSE,
            "problem-study rejects unknown action")) {
        return false;
    }

    wqn::protocol::v3::RequestMetadata metadata;
    metadata.request_id = "req_problem_manifest_01";
    metadata.boot_id = "boot_problem_study_01";
    metadata.firmware_version = "0.1.0-contract";
    std::string body;
    if (!Require(
            problems::BuildManifestRequest(metadata, 0, 50, &body) == ESP_OK,
            "problem-study manifest request build") ||
        !Require(
            body.find("\"cursor\":\"0\"") != std::string::npos,
            "problem-study cursor encoded exactly") ||
        !Require(
            body.find("problem.study.v1") != std::string::npos,
            "problem-study capability advertised")) {
        return false;
    }

    problems::ObservationRequest observe_request;
    observe_request.metadata = metadata;
    observe_request.metadata.request_id = "req_problem_observe_01";
    observe_request.problem_id = "33333333-3333-4333-8333-333333333333";
    observe_request.action = problems::ReviewAction::kHesitant;
    observe_request.occurred_at = "2026-07-28T03:20:00.000Z";
    if (!Require(
            problems::BuildObservationRequest(observe_request, &body) == ESP_OK,
            "problem-study observation request build") ||
        !Require(
            body.find("\"action\":\"hesitant\"") != std::string::npos,
            "problem-study action encoded") ||
        !Require(
            body.find("\"problem_id\":\"33333333-3333-4333-8333-333333333333\"") !=
                std::string::npos,
            "problem-study problem id encoded")) {
        return false;
    }
    observe_request.problem_id = "not-a-uuid";
    if (!Require(
            problems::BuildObservationRequest(observe_request, &body) ==
                ESP_ERR_INVALID_ARG,
            "problem-study refuses invalid problem id")) {
        return false;
    }

    // Pack row parsing: the same JSONL record the cloud freezes in
    // contracts/problem-study-v1 fixtures, both scan and body modes.
    wqn::WqnProblemEntry entry;
    if (!Require(
            wqn::ParseProblemRecordLine(kProblemPackRowV1, &entry, true) == ESP_OK,
            "problem pack row parses") ||
        !Require(entry.problem_id == "33333333-3333-4333-8333-333333333333", "pack row id") ||
        !Require(entry.title == "生物遗传综合题", "pack row title") ||
        !Require(
            entry.status == problems::ProblemStatus::kWrong,
            "pack row status") ||
        !Require(!entry.is_optional, "pack row optional flag") ||
        !Require(entry.parts.size() == 3, "pack row part count") ||
        !Require(entry.parts[0].index == 1, "pack row part index") ||
        !Require(entry.parts[0].type == "single_choice", "pack row part type") ||
        !Require(entry.parts[0].full_marks == 6, "pack row part marks") ||
        !Require(entry.parts[0].answer_text == "B", "pack row flattened answer") ||
        !Require(entry.parts[0].choices.size() == 4, "pack row part choices") ||
        !Require(entry.parts[0].choices[1].id == "B", "pack row choice id") ||
        !Require(
            entry.parts[0].choices[1].text == "基因的自由组合定律",
            "pack row choice text") ||
        !Require(entry.parts[1].choices.empty(), "pack row choice-less part") ||
        !Require(entry.parts[2].answer_text.empty(), "pack row essay empty answer") ||
        !Require(entry.image_ids.size() == 1, "pack row image ids") ||
        !Require(entry.solution_image_ids.size() == 1, "pack row solution image ids") ||
        !Require(
            entry.image_ids[0] ==
                "9e00e194c412bff778bfd1235b3b2b25a4f7f8b1d3ef1c72fca11d21b36d1e05",
            "pack row image id value")) {
        return false;
    }
    if (!Require(
            wqn::ParseProblemRecordLine(kProblemPackRowV1, &entry, false) == ESP_OK,
            "problem pack row scan parses") ||
        !Require(entry.parts.empty(), "pack row scan skips part bodies") ||
        !Require(entry.content_text.empty(), "pack row scan skips content") ||
        !Require(entry.image_ids.size() == 1, "pack row scan keeps image counts")) {
        return false;
    }
    return true;
}

bool CheckAiStreamHttpFailures()
{
    return Require(
               std::strcmp(wqn::internal::AiStreamHttpErrorCode(401), "unauthorized") == 0,
               "SSE 401 classification") &&
           Require(
               std::strcmp(wqn::internal::AiStreamHttpErrorCode(429), "rate_limited") == 0,
               "SSE 429 classification") &&
           Require(
               std::strcmp(wqn::internal::AiStreamHttpErrorCode(500), "model_failed") == 0,
               "SSE 500 classification") &&
           Require(
               wqn::internal::FinalizeAiStreamResult(true, ESP_OK) == ESP_FAIL,
               "fatal SSE HTTP status cannot complete successfully") &&
           Require(
               wqn::internal::FinalizeAiStreamResult(false, ESP_OK) == ESP_OK,
               "successful SSE stream remains successful");
}

// Exercises the note-body Markdown layout engine (ui/markdown_layout) over a
// showcase covering every stage-1 element, asserting each adornment class is
// produced and that the render/scroll-count paths agree. Runs on the UI-free
// boot self-test so a layout regression fails fast instead of on-panel.
bool CheckMarkdownLayout()
{
    using namespace device_ui_internal;
    static const char kShowcase[] =
        "# Heading 1\n"
        "## Heading 2\n"
        "### Heading 3\n"
        "Normal **bold** and *italic* and ~~strike~~ text.\n"
        "Inline `code` and a [link](https://example.com).\n"
        "An image ![diagram](http://img/x.png) inline.\n"
        "- item one\n"
        "- item two\n"
        "  - nested item\n"
        "1. first\n"
        "2. second\n"
        "> quoted line\n"
        ">> nested quote\n"
        "---\n"
        "```\ncode block\nsecond code line\n```\n"
        "| A | B | C |\n|---|---|---|\n| 1 | 2 | 3 |\n";

    const std::vector<MdLine> lines = LayoutMarkdown(kShowcase, 370);
    if (!Require(!lines.empty(), "markdown layout produced rows") ||
        !Require(
            CountMarkdownLines(kShowcase, 370) == lines.size(),
            "markdown count matches layout size")) {
        return false;
    }

    bool has_rule = false, has_heading_underline = false, has_bullet = false;
    bool has_code = false, has_quote = false, has_table = false, has_table_border = false;
    bool has_underline = false, has_codebox = false, has_strike = false;
    for (const MdLine& line : lines) {
        has_rule |= line.kind == MdLineKind::kRule;
        has_table |= line.kind == MdLineKind::kTableRow;
        has_table_border |= line.kind == MdLineKind::kTableRow && line.border_top;
        has_heading_underline |= line.rule_below;
        has_bullet |= line.bullet != MdBullet::kNone;
        has_code |= line.code;
        has_quote |= line.quote_depth > 0;
        for (const MdDecoration& deco : line.decorations) {
            has_underline |= deco.kind == MdDecoKind::kUnderline;
            has_codebox |= deco.kind == MdDecoKind::kCodeBox;
            has_strike |= deco.kind == MdDecoKind::kStrike;
        }
    }

    // A table wider than the native cap must degrade to plain text rows, never
    // kTableRow (the renderer only draws <=4 column grids).
    static const char kWideTable[] =
        "| a | b | c | d | e |\n|---|---|---|---|---|\n| 1 | 2 | 3 | 4 | 5 |\n";
    bool wide_downgraded = true;
    for (const MdLine& line : LayoutMarkdown(kWideTable, 370)) {
        if (line.kind == MdLineKind::kTableRow) wide_downgraded = false;
    }

    // A 4-column table of long cells still renders as a real grid (cells wrap,
    // columns scale down) -- it must NOT be demoted to source-like text rows.
    static const char kDenseTable[] =
        "| 语法类别 | Markdown 源码示例 | 实际渲染效果说明 | 边界极端情况测试 |\n"
        "| --- | --- | --- | --- |\n"
        "| 基础文本样式演示 | 粗体斜体删除线组合 | 显示的渲染结果 | 各种极端组合测试 |\n";
    bool dense_is_grid = false;
    for (const MdLine& line : LayoutMarkdown(kDenseTable, 370)) {
        if (line.kind == MdLineKind::kTableRow) dense_is_grid = true;
    }

    // Triple emphasis must strip completely; the old pairwise probe leaked a
    // literal '*' on each side ("*粗斜体*").
    const std::vector<MdLine> triple = LayoutMarkdown("***粗斜体***", 370);
    const bool triple_clean = triple.size() == 1 && triple[0].text == "粗斜体";

    // kMdNoSingleEmphasis (problem-face mode): math plain text keeps single
    // * / _ literal while double-marker bold still strips.
    const std::vector<MdLine> math =
        LayoutMarkdown("x*y*z 与 x_1 加 **粗体**", 370, kMdNoSingleEmphasis);
    const bool math_clean =
        math.size() == 1 && math[0].text == "x*y*z 与 x_1 加 粗体";

    // AI assistant width (378 px): the showcase lays out and the row-count
    // path agrees, mirroring the measure/draw split in page_ai.cpp.
    const std::vector<MdLine> ai_rows = LayoutMarkdown(kShowcase, 378);
    const bool ai_width_ok =
        !ai_rows.empty() && CountMarkdownLines(kShowcase, 378) == ai_rows.size();

    return Require(has_rule, "markdown horizontal rule") &&
           Require(has_heading_underline, "markdown heading underline") &&
           Require(has_bullet, "markdown list bullet") &&
           Require(has_code, "markdown code block") &&
           Require(has_quote, "markdown blockquote bar") &&
           Require(has_table && has_table_border, "markdown table with border") &&
           Require(has_underline, "markdown link underline") &&
           Require(has_codebox, "markdown inline code box") &&
           Require(has_strike, "markdown strikethrough") &&
           Require(wide_downgraded, "markdown wide table downgraded to text") &&
           Require(dense_is_grid, "markdown dense 4-col table renders as grid") &&
           Require(triple_clean, "markdown triple emphasis fully stripped") &&
           Require(math_clean, "markdown math mode keeps single emphasis literal") &&
           Require(ai_width_ok, "markdown AI width layout and count agree");
}

// Pure UTC calendar <-> epoch conversions behind the PCF8563 timekeeping
// bridge. Injected values only; no RTC hardware is touched here.
bool CheckRtcTimekeepConversions()
{
    using wqn::power::timekeep::CalendarFromUnixSeconds;
    using wqn::power::timekeep::RtcCalendar;
    using wqn::power::timekeep::UnixSecondsFromCalendar;

    // Known anchor: 2024-01-01T00:00:00Z, the shared "reasonable clock" floor.
    RtcCalendar anchor;
    const bool anchor_ok =
        CalendarFromUnixSeconds(1704067200, &anchor) &&
        anchor.year == 124 && anchor.month == 0 && anchor.day == 1 &&
        anchor.hour == 0 && anchor.min == 0 && anchor.sec == 0 &&
        anchor.weekday == 1;  // Monday

    // Leap day: 2024-01-01 was a Monday and January has 31 days, so
    // 2024-02-29 fell on a Thursday (index 4).
    int64_t leap_seconds = -1;
    RtcCalendar leap;
    const bool leap_ok =
        UnixSecondsFromCalendar(RtcCalendar{124, 1, 29, 12, 34, 56, 4},
                                &leap_seconds) &&
        CalendarFromUnixSeconds(leap_seconds, &leap) &&
        leap.year == 124 && leap.month == 1 && leap.day == 29 &&
        leap.hour == 12 && leap.min == 34 && leap.sec == 56 && leap.weekday == 4;

    // Century window: 2099-12-31T23:59:59Z is representable; 2100-01-01 is not.
    int64_t last_second = 0;
    const bool upper_ok =
        UnixSecondsFromCalendar(RtcCalendar{199, 11, 31, 23, 59, 59, 5},
                                &last_second) &&
        last_second == 4102444799;
    RtcCalendar beyond;
    const bool beyond_rejected = !CalendarFromUnixSeconds(4102444800, &beyond);

    // Round-trip identity across the representable range.
    constexpr int64_t kProbeTimes[] = {
        946684800,   // 2000-01-01T00:00:00Z
        951782400,   // 2000-02-28T00:00:00Z
        1704067200,
        2051222400,
        4102444799,  // last representable second
    };
    bool round_trip_ok = true;
    for (const int64_t probe : kProbeTimes) {
        RtcCalendar forward;
        int64_t back = -1;
        if (!CalendarFromUnixSeconds(probe, &forward) ||
            !UnixSecondsFromCalendar(forward, &back) ||
            back != probe) {
            round_trip_ok = false;
            break;
        }
    }

    // Register-level range validation mirrors Pcf8563WriteTime rejections.
    const bool range_ok =
        !UnixSecondsFromCalendar(RtcCalendar{99, 0, 1, 0, 0, 0, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{200, 0, 1, 0, 0, 0, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{124, 12, 1, 0, 0, 0, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{124, 0, 0, 0, 0, 0, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{124, 0, 1, 24, 0, 0, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{124, 0, 1, 0, 60, 0, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{124, 0, 1, 0, 0, 60, 0}, &last_second) &&
        !UnixSecondsFromCalendar(RtcCalendar{124, 0, 1, 0, 0, 0, 7}, &last_second);

    return Require(anchor_ok, "rtc timekeep 2024-01-01 anchor") &&
           Require(leap_ok, "rtc timekeep leap-day round trip") &&
           Require(upper_ok && beyond_rejected, "rtc timekeep century window") &&
           Require(round_trip_ok, "rtc timekeep round trip identity") &&
           Require(range_ok, "rtc timekeep register range rejection");
}

// ---- agent-gateway-v0 ----------------------------------------------------
//
// Every literal below is the golden fixture in
// `contracts/agent-gateway-v0/fixtures/` copied verbatim, and every negative
// case is that literal mutated. The CMake-side check is a SHA of the schema
// against `manifest.json`; this one is what actually proves the firmware's
// parser still accepts what the schema accepts. Editing one without the other
// makes the hash pass while testing nothing, which is why both note it.
#if CONFIG_WQN_AGENT_ENABLE

// `valid/question-stream.json`. The frames are split into an array of
// `{event, data}` pairs so the helper below can walk them in order.
constexpr char kAgentQuestionStream[] = R"json([
  { "event": "agent.accepted", "data": {} },
  {
    "event": "agent.question",
    "data": {
      "session_id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
      "question_id": "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9G#0",
      "title": "要写入哪个错题本？",
      "options": [
        { "value": "math", "label": "数学错题本" },
        { "value": "physics", "label": "物理错题本" }
      ]
    }
  },
  { "event": "agent.text.delta", "data": { "delta": "已写入数学错题本。" } },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/question-empty-options.json`. A field the device cannot render as a
// choice (free text, or a list past the frame budget) is projected as an ask
// with no options: the UI shows the title plus the 自定义回答 escape, which
// aborts the run. The frame is legal and must reach the UI.
constexpr char kAgentQuestionEmptyOptions[] = R"json([
  { "event": "agent.accepted", "data": {} },
  {
    "event": "agent.question",
    "data": {
      "session_id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
      "question_id": "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9H#0",
      "title": "请用一句话描述这道题的错因",
      "options": []
    }
  },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/question-many-options.json`: eight options is the contract maximum.
constexpr char kAgentQuestionManyOptions[] = R"json([
  { "event": "agent.accepted", "data": {} },
  {
    "event": "agent.question",
    "data": {
      "session_id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
      "question_id": "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9J#0",
      "title": "选择要使用的题库",
      "options": [
        { "value": "math", "label": "数学" },
        { "value": "physics", "label": "物理" },
        { "value": "chemistry", "label": "化学" },
        { "value": "biology", "label": "生物" },
        { "value": "history", "label": "历史" },
        { "value": "geography", "label": "地理" },
        { "value": "politics", "label": "政治" },
        { "value": "english", "label": "英语" }
      ]
    }
  },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `invalid/question-too-many-options.json`: nine options is past the contract
// bound. The parser must refuse the frame, not truncate it -- a truncated list
// would silently hide answers.
constexpr char kAgentQuestionTooManyOptions[] = R"json([
  { "event": "agent.accepted", "data": {} },
  {
    "event": "agent.question",
    "data": {
      "session_id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
      "question_id": "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9K#0",
      "title": "选项过多的提问",
      "options": [
        { "value": "o1", "label": "选项一" },
        { "value": "o2", "label": "选项二" },
        { "value": "o3", "label": "选项三" },
        { "value": "o4", "label": "选项四" },
        { "value": "o5", "label": "选项五" },
        { "value": "o6", "label": "选项六" },
        { "value": "o7", "label": "选项七" },
        { "value": "o8", "label": "选项八" },
        { "value": "o9", "label": "选项九" }
      ]
    }
  },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/subagent-ask-stream.json`. Both asks name a session that is not the one
// the device attached to: a subagent has its own id and raises its asks against
// it, and both reply routes are scoped to whichever session the frame names.
constexpr char kAgentSubagentAskStream[] = R"json([
  { "event": "agent.accepted", "data": {} },
  { "event": "agent.status", "data": { "status": "running", "message": "已接取任务" } },
  {
    "event": "agent.tool",
    "data": {
      "tool": "notebook.search",
      "call_id": "call_01J8ZQ5R8W3P1Y4N7C0D2E6F9G",
      "status": "running",
      "preview": "query=极限"
    }
  },
  {
    "event": "agent.permission",
    "data": {
      "session_id": "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1",
      "permission_id": "prm_01J8ZQ5R8W3P1Y4N7C0D2SUBA1",
      "type": "notebook.write",
      "title": "子任务请求写入错题本",
      "preview": "题目 129 · 追加 1 条记录"
    }
  },
  {
    "event": "agent.question",
    "data": {
      "session_id": "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1",
      "question_id": "frm_01J8ZQ5R8W3P1Y4N7C0D2SUBA1#0",
      "title": "子任务的提问：追加到哪里？",
      "options": [
        { "value": "math", "label": "数学错题本" },
        { "value": "physics", "label": "物理错题本" }
      ]
    }
  },
  { "event": "agent.text.delta", "data": { "delta": "子任务已写入数学错题本。" } },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/reasoning-stream.json`.
constexpr char kAgentReasoningStream[] = R"json([
  { "event": "agent.accepted", "data": {} },
  { "event": "agent.status", "data": { "status": "running", "message": "已接取任务" } },
  { "event": "agent.reasoning.delta", "data": { "delta": "先判断极限类型：" } },
  { "event": "agent.reasoning.delta", "data": { "delta": "属于 0/0 型。" } },
  { "event": "agent.text.delta", "data": { "delta": "用洛必达法则，" } },
  { "event": "agent.reasoning.delta", "data": { "delta": "再检查分母导数。" } },
  { "event": "agent.text.delta", "data": { "delta": "分子分母同时求导。" } },
  {
    "event": "agent.reasoning",
    "data": { "text": "先判断极限类型：属于 0/0 型。再检查分母导数。" }
  },
  { "event": "agent.text", "data": { "text": "用洛必达法则，分子分母同时求导。" } },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/error-retry-stream.json`. An error is not the end of a run: the
// gateway marks a retryable upstream step failure `fatal: false` and keeps the
// stream open, so the run that follows it is still a success.
constexpr char kAgentErrorRetryStream[] = R"json([
  { "event": "agent.accepted", "data": {} },
  { "event": "agent.status", "data": { "status": "running", "message": "已接取任务" } },
  {
    "event": "agent.error",
    "data": { "message": "上游步骤失败，正在重试", "fatal": false }
  },
  { "event": "agent.status", "data": { "status": "retry", "message": "第 1 次重试" } },
  {
    "event": "agent.tool",
    "data": {
      "tool": "notebook.search",
      "call_id": "call_01J8ZQ5R8W3P1Y4N7C0D2E6F9G",
      "status": "done",
      "preview": "3 条结果"
    }
  },
  { "event": "agent.text.delta", "data": { "delta": "重试后已找到 3 道同类题。" } },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/round-boundary-stream.json`. The frame pair that ends every round at
// detail >= 1, and the reason the C1/C2 pair of this plan had to ship in order:
// the gateway emits BOTH channels' commit frame with an empty string, and a
// device that receives it before its firmware half has retired the round's
// message ids writes the next round's answer into the entry still holding the
// previous round's.
//
// The payload is legal -- the schema requires `text` present but puts no
// minLength on it -- so this is a frame the parser must accept, not one it may
// drop. This is the fixture the plan's §七 L2 called for: until it existed,
// nothing on the host side had ever replayed an empty stream frame, and the
// whole of Stage A went in with zero parser coverage. The one "text": "" that
// did exist here is a history assistant row, which is a different shape over a
// different route.
constexpr char kAgentRoundBoundaryStream[] = R"json([
  { "event": "agent.accepted", "data": {} },
  { "event": "agent.status", "data": { "status": "running", "message": "已接取任务" } },
  { "event": "agent.reasoning.delta", "data": { "delta": "第一轮：先判断极限类型。" } },
  { "event": "agent.text.delta", "data": { "delta": "第一种做法是洛必达法则。" } },
  { "event": "agent.reasoning", "data": { "text": "" } },
  { "event": "agent.text", "data": { "text": "" } },
  { "event": "agent.reasoning.delta", "data": { "delta": "第二轮：再检查分母导数。" } },
  { "event": "agent.text.delta", "data": { "delta": "分子分母同时求导。" } },
  { "event": "agent.reasoning", "data": { "text": "" } },
  { "event": "agent.text", "data": { "text": "" } },
  { "event": "agent.status", "data": { "status": "idle", "message": "执行完成" } }
])json";

// `valid/accepted-without-data-stream.json`. The shape that proved the parser
// disagreed with its own schema. streamFrame requires only `event` and lists
// `data` as optional, with the description "Empty for the two acknowledgements" --
// so a gateway that omits the field entirely is conformant, and the device parsed
// an absent payload as an empty JSON document, got null, and dropped BOTH
// acknowledgements as invalid_response. Losing `agent.accepted` loses the
// transition into kRunning and "Agent 执行中"; losing `agent.attached` loses the
// one frame that says the observe stream is connected. Neither had a symptom the
// user could report beyond "nothing happened", which is why nothing caught it.
//
// Note how the first two frames differ from every other fixture in this file:
// they carry NO `data` key, and ReplayAgentStream hands the parser an empty string
// for exactly that reason. `"data": {}` was always accepted -- this fixture is
// the case that was not.
constexpr char kAgentAcceptedWithoutDataStream[] = R"json([
  { "event": "agent.accepted" },
  { "event": "agent.attached" },
  { "event": "agent.status", "data": { "status": "running", "message": "已在别处开始" } },
  { "event": "agent.text.delta", "data": { "delta": "继续整理第 2 题。" } },
  { "event": "agent.status", "data": { "status": "idle", "message": "观察结束" } }
])json";

// `valid/history-response.json`.
constexpr char kAgentHistory[] = R"json({
  "success": true,
  "data": {
    "messages": [
      { "role": "user", "text": "帮我把这道极限题的步骤整理成错题本" },
      {
        "role": "assistant",
        "text": "",
        "thinking": "先确认题目给出的条件是否足以使用洛必达法则，再决定是否需要分情况讨论。",
        "tools": [
          { "name": "notebook.search", "status": "done", "preview": "query=极限" }
        ]
      },
      {
        "role": "assistant",
        "text": "已找到 3 道同类题，并写入错题本。",
        "tools": [
          { "name": "notebook.search", "status": "done", "preview": "query=极限" },
          { "name": "notebook.write", "status": "running", "preview": "题目 128" }
        ]
      },
      { "role": "user", "text": "第二题也用同样的步骤" },
      { "role": "assistant", "text": "好的，第二题是 1 的无穷次幂型，先取对数再求极限。" }
    ]
  }
})json";

// `valid/run-request-with-id.json`. The boot self-test has no schema validator,
// so this fixture is asserted by hand: the id must be exactly 16 lowercase hex
// characters, which is both what the cloud's `request_id` pattern accepts and
// what GenerateRequestId() mints for the run body.
constexpr char kAgentRunRequestWithId[] = R"json({
  "text": "帮我把这道极限题的步骤整理成错题本",
  "confirmed": true,
  "request_id": "0123456789abcdef"
})json";

// `valid/sessions-list-response.json`. Until the row walk was split out of
// ListOpenCodeSessions into ParseOpenCodeSessionsBody, ZERO assertions in this
// self-test touched `outcome` -- the field the picker's 运行中 marker is drawn
// from and the field AgentRunInFlightLocked reads to decide whether the device
// sleeps. Four rows on purpose, because each is a different answer:
//   running    -> kRunning  : the only value that produces a marker or holds a lease
//   succeeded  -> kSucceeded: settled, no marker
//   unknown    -> kUnknown  : the explicit unknown
//   absent     -> kUnknown  : a relay predating the field, and it must still load
constexpr char kAgentSessionsList[] = R"json({
  "success": true,
  "data": {
    "sessions": [
      {
        "id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
        "title": "考研数学 · 强化班错题整理",
        "updatedAt": 1758432000000,
        "outcome": "running"
      },
      {
        "id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E8A",
        "title": "英语作文批改",
        "updatedAt": 1758345600000,
        "outcome": "succeeded"
      },
      {
        "id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E9B",
        "title": "新 Session",
        "updatedAt": 1758262400000,
        "outcome": "unknown"
      },
      {
        "id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4EAC",
        "updatedAt": 1758178800000
      }
    ]
  }
})json";

// `invalid/sessions-list-bad-outcome.json`. INVALID per the schema -- `outcome`
// is an enum of five values (running / succeeded / interrupted / failed /
// unknown), and "running-maybe" is not one of them, which is why this file
// lives under `invalid/` and not `valid/`.
//
// The device must still NOT fail the request on it: the readable rows are worth
// showing, and one unclassifiable row taking the whole picker down is strictly
// worse than a missing marker. That tolerance is defence in depth, not a
// reading of the schema -- a gateway running a newer vocabulary, or one that
// predates this enum, sends exactly this shape. ParseSessionOutcome maps every
// unrecognised value to kUnknown, which is also the direction that fails safe
// for the sleep lease: no marker, no lease.
//
// This fixture is the zero-coverage bug's other half: without it,
// "unknown maps to unknown" was an assumption rather than a measured fact.
//
// (The first version of this comment claimed the schema types `outcome` as an
// open string. It does not -- it is the enum above. The behaviour being tested
// was right; the reason written next to it was not, and a reader who trusted it
// would conclude the fixture belonged in `valid/` and move it.)
constexpr char kAgentSessionsBadOutcome[] = R"json({
  "success": true,
  "data": {
    "sessions": [
      {
        "id": "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
        "title": "x",
        "updatedAt": 1758432000000,
        "outcome": "running-maybe"
      }
    ]
  }
})json";

// Replay one fixture's `{event, data}` pairs through the frame parser, handing
// each event to `visit`. Parsing stops at the first frame the parser refuses,
// so a caller cannot accidentally assert on a frame that was dropped.
template <typename Visit>
bool ReplayAgentStream(const char* literal, Visit visit)
{
    cJSON* frames = cJSON_Parse(literal);
    const int count = cJSON_IsArray(frames) ? cJSON_GetArraySize(frames) : 0;
    for (int index = 0; index < count; ++index) {
        const cJSON* frame = cJSON_GetArrayItem(frames, index);
        const char* event = cJSON_GetStringValue(
            cJSON_GetObjectItemCaseSensitive(frame, "event"));
        char* data = cJSON_PrintUnformatted(
            cJSON_GetObjectItemCaseSensitive(frame, "data"));
        const std::string payload = data != nullptr ? data : "";
        cJSON_free(data);
        wqn::OpenCodeEvent parsed;
        const esp_err_t result =
            wqn::ParseOpenCodeAgentFrame(event != nullptr ? event : "", payload, &parsed);
        if (!visit(index, result, parsed)) {
            cJSON_Delete(frames);
            return false;
        }
    }
    cJSON_Delete(frames);
    return count > 0;
}

bool CheckAgentGatewayV0Contract()
{
    // --- question stream: a question is read as one, with its step id --------
    int question_frames = 0;
    bool question_ids_ok = true;
    if (!ReplayAgentStream(kAgentQuestionStream,
                           [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                               ++question_frames;
                               if (index == 1) {
                                   if (!Require(
                                           result == ESP_OK,
                                           "agent question frame parses") ||
                                       !Require(
                                           event.kind == wqn::OpenCodeEventKind::kQuestion,
                                           "agent question kind") ||
                                       !Require(
                                           event.session_id ==
                                               "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
                                           "agent question session") ||
                                       !Require(
                                           event.question_id ==
                                               "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9G#0",
                                           "agent question id") ||
                                       !Require(
                                           event.text == "要写入哪个错题本？",
                                           "agent question title") ||
                                       !Require(
                                           event.question_options.size() == 2,
                                           "agent question option count") ||
                                       !Require(
                                           event.question_options[0].value == "math" &&
                                               event.question_options[0].label == "数学错题本",
                                           "agent question first option") ||
                                       !Require(
                                           event.question_options[1].value == "physics" &&
                                               event.question_options[1].label == "物理错题本",
                                           "agent question second option")) {
                                       question_ids_ok = false;
                                       return false;
                                   }
                               }
                               // The last frame is the terminator: without it the
                               // device would sit out the 5-minute socket timeout.
                               if (index == 3 &&
                                   !Require(
                                       result == ESP_OK &&
                                           event.kind == wqn::OpenCodeEventKind::kStatus &&
                                           event.status == "idle",
                                       "agent question stream terminates on idle")) {
                                   question_ids_ok = false;
                                   return false;
                               }
                               return true;
                           }) ||
        !Require(question_frames == 4, "agent question stream frame count") ||
        !Require(question_ids_ok, "agent question option projection")) {
        return false;
    }

    // --- question option bounds: 0 is the abort-only ask, 9 is a violation ---
    //
    // `options` is minItems 0 / maxItems 8 in the contract. The empty edge is
    // what lets a field with nothing to choose between stay visible (the UI
    // then offers only 自定义回答); the top edge is refused rather than
    // truncated, because a truncated list silently hides answers.
    if (!ReplayAgentStream(
            kAgentQuestionManyOptions,
            [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                if (index != 1) {
                    return true;
                }
                return Require(
                    result == ESP_OK &&
                        event.kind == wqn::OpenCodeEventKind::kQuestion &&
                        event.question_options.size() == 8,
                    "agent question accepts eight options");
            })) {
        return false;
    }
    if (!ReplayAgentStream(
            kAgentQuestionEmptyOptions,
            [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                if (index != 1) {
                    return true;
                }
                return Require(
                    result == ESP_OK &&
                        event.kind == wqn::OpenCodeEventKind::kQuestion &&
                        event.question_options.empty() &&
                        event.question_id ==
                            "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9H#0",
                    "agent question accepts empty options");
            })) {
        return false;
    }
    if (!ReplayAgentStream(
            kAgentQuestionTooManyOptions,
            [&](int index, esp_err_t result, const wqn::OpenCodeEvent&) {
                if (index != 1) {
                    return true;
                }
                return Require(
                    result == ESP_ERR_INVALID_RESPONSE,
                    "agent question rejects nine options");
            })) {
        return false;
    }

    // --- subagent asks: the owning session is not the attached one ------------
    //
    // The relay watches the attached session and every child of it, and a child
    // raises its asks against its own id. Both reply routes are session-scoped
    // upstream, so a frame that does not carry the owning session is an ask the
    // device cannot answer: the reply lands on the attached session and 404s.
    // This is the fixture that keeps the field from being dropped as decorative.
    int subagent_asks = 0;
    bool subagent_ok = true;
    if (!ReplayAgentStream(kAgentSubagentAskStream,
                           [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                               if (index != 3 && index != 4) {
                                   return true;
                               }
                               ++subagent_asks;
                               const bool is_permission =
                                   event.kind == wqn::OpenCodeEventKind::kPermission;
                               if (!Require(
                                       result == ESP_OK &&
                                           (is_permission ||
                                            event.kind == wqn::OpenCodeEventKind::kQuestion) &&
                                           event.session_id ==
                                               "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1" &&
                                           (is_permission
                                                ? event.permission_id ==
                                                      "prm_01J8ZQ5R8W3P1Y4N7C0D2SUBA1"
                                                : event.question_id ==
                                                      "frm_01J8ZQ5R8W3P1Y4N7C0D2SUBA1#0"),
                                       "agent subagent ask names its own session")) {
                                   subagent_ok = false;
                                   return false;
                               }
                               return true;
                           }) ||
        !Require(subagent_asks == 2, "agent subagent ask count") ||
        !Require(subagent_ok, "agent subagent ask session attribution")) {
        return false;
    }

    // The reply session is chosen here, not at the POST: the ask's own id wins,
    // and anything that is not a session id falls back to the attached session,
    // which is the behaviour the device had before the field existed. Asserted
    // because the fallback is silent -- a reply to the wrong session 404s rather
    // than reporting a routing bug.
    const wqn::OpenCodeOutboundReply child_permission{
        "prm_01J8ZQ5R8W3P1Y4N7C0D2SUBA1", true, false, {},
        "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1", {}};
    const wqn::OpenCodeOutboundReply child_question{
        "prm_unused", true, true, "frm_01J8ZQ5R8W3P1Y4N7C0D2SUBA1#0",
        "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1", "math"};
    const wqn::OpenCodeOutboundReply legacy_permission{
        "prm_01J8ZQ5R8W3P1Y4N7C0D2E6F9G", true, false, {}, {}, {}};
    const std::string attached = "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F";
    if (!Require(
            wqn::OpenCodeReplySessionId(child_permission, attached) ==
                "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1" &&
                wqn::OpenCodeReplySessionId(child_question, attached) ==
                    "ses_01J8ZQ4K7V2N9X0M3B6C5SUBA1" &&
                wqn::OpenCodeReplySessionId(legacy_permission, attached) == attached,
            "agent reply session attribution")) {
        return false;
    }

    // --- reasoning stream: thinking is its own channel (P1 regression) ------
    //
    // The invariant is negative as much as positive: no reasoning payload may
    // surface as a text event, so a gateway that mapped `session.reasoning.delta`
    // onto `agent.text.delta` would be caught here rather than as
    // chain-of-thought inside an answer.
    int reasoning_deltas = 0;
    int text_deltas = 0;
    bool reasoning_ok = true;
    if (!ReplayAgentStream(kAgentReasoningStream,
                           [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                               if (!Require(result == ESP_OK, "agent reasoning frame parses")) {
                                   reasoning_ok = false;
                                   return false;
                               }
                               switch (event.kind) {
                                   case wqn::OpenCodeEventKind::kReasoningDelta:
                                       ++reasoning_deltas;
                                       if (event.text != "先判断极限类型：" &&
                                           event.text != "属于 0/0 型。" &&
                                           event.text != "再检查分母导数。") {
                                           reasoning_ok = false;
                                           return false;
                                       }
                                       break;
                                   case wqn::OpenCodeEventKind::kTextDelta:
                                       ++text_deltas;
                                       if (event.text != "用洛必达法则，" &&
                                           event.text != "分子分母同时求导。") {
                                           reasoning_ok = false;
                                           return false;
                                       }
                                       break;
                                   case wqn::OpenCodeEventKind::kReasoning:
                                       // Repair frame: replaces the thinking block.
                                       if (event.text !=
                                           "先判断极限类型：属于 0/0 型。再检查分母导数。") {
                                           reasoning_ok = false;
                                           return false;
                                       }
                                       break;
                                   case wqn::OpenCodeEventKind::kText:
                                       if (event.text != "用洛必达法则，分子分母同时求导。") {
                                           reasoning_ok = false;
                                           return false;
                                       }
                                       break;
                                   default:
                                       break;
                               }
                               if (index == 9 &&
                                   !Require(
                                       event.kind == wqn::OpenCodeEventKind::kStatus &&
                                           event.status == "idle",
                                       "agent reasoning stream terminates on idle")) {
                                   reasoning_ok = false;
                                   return false;
                               }
                               return true;
                           }) ||
        !Require(reasoning_ok, "agent reasoning channel separation") ||
        !Require(reasoning_deltas == 3, "agent reasoning delta count") ||
        !Require(text_deltas == 2, "agent text delta count")) {
        return false;
    }

    // --- whitelist: an event name outside the vocabulary is dropped ---------
    wqn::OpenCodeEvent unknown_event;
    if (!Require(
            wqn::ParseOpenCodeAgentFrame("session.text.delta", R"json({"delta":"x"})json",
                                         &unknown_event) == ESP_ERR_NOT_SUPPORTED,
            "agent stream drops upstream event names")) {
        return false;
    }

    // --- retry stream: a non-fatal error is not a failed run ----------------
    //
    // The gateway projects a retryable upstream step failure as `agent.error`
    // with `fatal: false`. The device must read that as "keep going": treating
    // every error as terminal locked a run that later succeeded into 失败, and
    // the failure flag then closed every later tool block as an error too.
    int retry_frames = 0;
    bool retry_ok = true;
    if (!ReplayAgentStream(kAgentErrorRetryStream,
                           [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                               ++retry_frames;
                               if (!Require(result == ESP_OK, "agent retry frame parses")) {
                                   retry_ok = false;
                                   return false;
                               }
                               if (index == 2) {
                                   if (!Require(
                                           event.kind == wqn::OpenCodeEventKind::kError,
                                           "agent retry error kind") ||
                                       !Require(
                                           event.text == "上游步骤失败，正在重试",
                                           "agent retry error text") ||
                                       !Require(
                                           !event.fatal,
                                           "agent retry error is not fatal")) {
                                       retry_ok = false;
                                       return false;
                                   }
                               }
                               // The run survives the error: the frames after it
                               // must still reach the device.
                               if (index == 4 && !Require(
                                                      event.kind ==
                                                              wqn::OpenCodeEventKind::kTool &&
                                                          event.tool == "notebook.search" &&
                                                          event.call_id ==
                                                              "call_01J8ZQ5R8W3P1Y4N7C0D2E"
                                                              "6F9G",
                                                      "agent retry tool frame after error")) {
                                   retry_ok = false;
                                   return false;
                               }
                               if (index == 6 &&
                                   !Require(
                                       event.kind == wqn::OpenCodeEventKind::kStatus &&
                                           event.status == "idle",
                                       "agent retry stream terminates on idle")) {
                                   retry_ok = false;
                                   return false;
                               }
                               return true;
                           }) ||
        !Require(retry_ok, "agent retry error keeps the run alive") ||
        !Require(retry_frames == 7, "agent retry stream frame count")) {
        return false;
    }

    // --- the round-boundary commit frames, both channels empty --------------
    //
    // Section seven item L2 of doc/1005: the gateway's round boundary is BOTH
    // channels' commit frame sent with an empty string, and nothing on the host
    // side had ever replayed one. The parser half is what lives here -- an empty
    // `text` is schema-legal, so the frame must arrive as kText/kReasoning with
    // an empty string, not as ESP_ERR_INVALID_RESPONSE. Dropping it would leave
    // the device waiting for a boundary that never comes, which is the splice
    // this plan exists to remove.
    //
    // What is deliberately NOT asserted here: the id retirement that C2 added on
    // top of the parse (A4/A5/A6 in opencode_session.cpp). Those live in a
    // static frame handler the fixture cannot reach, so this pins the wire half
    // only. The invariant they must preserve -- "clear buffer and invalidate the
    // id always appear together" -- is item L1's, and L1 extracted it as a pure
    // function for exactly that reason.
    int boundary_empty_text = 0;
    int boundary_empty_reasoning = 0;
    bool boundary_ok = true;
    if (!ReplayAgentStream(kAgentRoundBoundaryStream,
                           [&](int index, esp_err_t result, const wqn::OpenCodeEvent& event) {
                               if (!Require(result == ESP_OK,
                                            "agent round-boundary frame parses")) {
                                   boundary_ok = false;
                                   return false;
                               }
                               // Both channels' commit frames are the empty ones
                               // at indices 4, 5, 8 and 9. The deltas around them
                               // carry the round's text, so a parser that
                               // silently swallowed an empty payload would still
                               // see a plausible stream -- which is why the empty
                               // ones are counted rather than assumed.
                               if (index == 4 || index == 8) {
                                   if (event.kind != wqn::OpenCodeEventKind::kReasoning ||
                                       !event.text.empty()) {
                                       boundary_ok = false;
                                       return false;
                                   }
                                   ++boundary_empty_reasoning;
                                   return true;
                               }
                               if (index == 5 || index == 9) {
                                   if (event.kind != wqn::OpenCodeEventKind::kText ||
                                       !event.text.empty()) {
                                       boundary_ok = false;
                                       return false;
                                   }
                                   ++boundary_empty_text;
                                   return true;
                               }
                               // The deltas keep their payload: an empty-string
                               // check alone cannot tell "the boundary frame"
                               // from "every frame arrived blank".
                               if (index == 2 && event.text != "第一轮：先判断极限类型。") {
                                   boundary_ok = false;
                                   return false;
                               }
                               if (index == 3 && event.text != "第一种做法是洛必达法则。") {
                                   boundary_ok = false;
                                   return false;
                               }
                               if (index == 6 && event.text != "第二轮：再检查分母导数。") {
                                   boundary_ok = false;
                                   return false;
                               }
                               if (index == 7 && event.text != "分子分母同时求导。") {
                                   boundary_ok = false;
                                   return false;
                               }
                               // The terminator is still idle: the boundary
                               // frames are not the end of the stream, and
                               // without this the device would sit out the
                               // five-minute socket timeout.
                               if (index == 10 &&
                                   !Require(event.kind == wqn::OpenCodeEventKind::kStatus &&
                                                    event.status == "idle",
                                            "agent round-boundary stream still terminates on "
                                            "idle")) {
                                   boundary_ok = false;
                                   return false;
                               }
                               return true;
                           }) ||
        !Require(boundary_ok, "agent round-boundary frames are accepted as empty") ||
        !Require(boundary_empty_reasoning == 2,
                 "agent round boundary empties the reasoning channel twice") ||
        !Require(boundary_empty_text == 2,
                 "agent round boundary empties the text channel twice")) {
        return false;
    }

    // --- the two acknowledgements are legal with NO `data` at all ------------
    //
    // [contract-ack] The schema requires only `event`; `data` is optional and
    // described as "Empty for the two acknowledgements". The parser used to
    // parse the absent payload as an empty document and drop the frame as
    // invalid_response, so a conformant gateway lost both acknowledgements. The
    // positives below pin the fix; the negatives pin the line it is NOT allowed
    // to cross, because accepting an empty payload for an event whose data the
    // schema requires would silently swallow a frame the device needs but cannot
    // act on -- a delta with no text is a dropped answer, not an empty one.
    {
        bool ack_ok = true;
        int ack_frames = 0;
        int accepted_seen = 0;
        int attached_seen = 0;
        if (!ReplayAgentStream(kAgentAcceptedWithoutDataStream,
                               [&](int index, esp_err_t result,
                                   const wqn::OpenCodeEvent& event) {
                                   ++ack_frames;
                                   if (!Require(result == ESP_OK,
                                                "agent frame with absent data parses")) {
                                       ack_ok = false;
                                       return false;
                                   }
                                   if (index == 0) {
                                       if (event.kind !=
                                           wqn::OpenCodeEventKind::kAccepted) {
                                           ack_ok = false;
                                           return false;
                                       }
                                       ++accepted_seen;
                                       return true;
                                   }
                                   if (index == 1) {
                                       if (event.kind !=
                                           wqn::OpenCodeEventKind::kAttached) {
                                           ack_ok = false;
                                           return false;
                                       }
                                       ++attached_seen;
                                       return true;
                                   }
                                   // The stream is still a well-formed run
                                   // around the two bare frames: the terminator
                                   // matters most, since a stream that does not
                                   // end on idle is stream_incomplete and the
                                   // device sits out the socket timeout.
                                   if (index == 2 &&
                                       (event.kind != wqn::OpenCodeEventKind::kStatus ||
                                        event.status != "running")) {
                                       ack_ok = false;
                                       return false;
                                   }
                                   if (index == 3 &&
                                       (event.kind !=
                                            wqn::OpenCodeEventKind::kTextDelta ||
                                        event.text != "继续整理第 2 题。")) {
                                       ack_ok = false;
                                       return false;
                                   }
                                   if (index == 4 &&
                                       (event.kind != wqn::OpenCodeEventKind::kStatus ||
                                        event.status != "idle")) {
                                       ack_ok = false;
                                       return false;
                                   }
                                   return true;
                               }) ||
            !Require(ack_ok, "agent acknowledgements parse with no data") ||
            !Require(ack_frames == 5, "agent ack stream replays all five frames") ||
            !Require(accepted_seen == 1, "agent accepted survives an absent data") ||
            !Require(attached_seen == 1, "agent attached survives an absent data")) {
            return false;
        }
        // The negatives. Each is a direct call rather than a fixture, because
        // none of them is a legal stream: they are the shapes the whitelist must
        // still refuse, replayed one frame at a time.
        wqn::OpenCodeEvent dropped;
        if (!Require(wqn::ParseOpenCodeAgentFrame("agent.text", "", &dropped) ==
                         ESP_ERR_INVALID_RESPONSE,
                     "agent text with absent data is refused") ||
            !Require(wqn::ParseOpenCodeAgentFrame("agent.status", "", &dropped) ==
                         ESP_ERR_INVALID_RESPONSE,
                     "agent status with absent data is refused") ||
            !Require(wqn::ParseOpenCodeAgentFrame(
                         "agent.not_a_real_event", "{}", &dropped) ==
                         ESP_ERR_NOT_SUPPORTED,
                     "an unknown agent event is refused as unsupported")) {
            return false;
        }
    }

    // --- an absent `text` reads as an empty one, and that is the safe way ---
    //
    // Noted here because the replay above cannot tell the two apart, and a
    // reader who assumes the parser checks presence would conclude this fixture
    // proves something it does not. JsonString returns "" for a missing key, so
    // `{"text": ""}` and `{}` both arrive as kText with an empty string.
    //
    // The direction is the safe one: reading an absent field as empty can only
    // cause an EXTRA round boundary -- retire the id, clear the visible buffer,
    // let the next delta append at the tail -- whereas treating an empty string
    // as absent would skip a boundary the cloud really sent and reproduce the
    // splice this plan removes. The same tolerance the status frame has always
    // had. Adding a presence check would be the stricter-looking and wronger
    // choice.
    wqn::OpenCodeEvent absent_text_event;
    if (!Require(
            wqn::ParseOpenCodeAgentFrame("agent.text", R"json({})json",
                                         &absent_text_event) == ESP_OK,
            "agent text without a payload still parses") ||
        !Require(absent_text_event.kind == wqn::OpenCodeEventKind::kText,
                 "agent text without a payload is still a text frame") ||
        !Require(absent_text_event.text.empty(),
                 "agent text without a payload reads as empty")) {
        return false;
    }

    // --- `fatal` is opt-out: absent means the run is over --------------------
    //
    // A gateway that predates the field must keep its original meaning, so an
    // absent (or true) flag is terminal rather than silently downgrading every
    // error into a recoverable one.
    wqn::OpenCodeEvent error_event;
    if (!Require(
            wqn::ParseOpenCodeAgentFrame("agent.error", R"json({"message":"x"})json",
                                         &error_event) == ESP_OK,
            "agent error without fatal parses") ||
        !Require(error_event.fatal, "agent error without fatal is terminal") ||
        !Require(
            wqn::ParseOpenCodeAgentFrame("agent.error",
                                         R"json({"message":"x","fatal":true})json",
                                         &error_event) == ESP_OK,
            "agent error with fatal true parses") ||
        !Require(error_event.fatal, "agent error with fatal true is terminal")) {
        return false;
    }

    // --- `call_id` separates two calls of the same tool ----------------------
    //
    // Upstream only pairs the tool name with the frame that announces the call,
    // and the frames that end it carry just the id. The gateway echoes that id
    // so the device can keep two calls of one tool as two blocks; when it is
    // absent (a mid-run attach) the device falls back to merging by name.
    wqn::OpenCodeEvent tool_event;
    if (!Require(
            wqn::ParseOpenCodeAgentFrame(
                "agent.tool",
                R"json({"tool":"notebook.search","call_id":"call_a","status":"running"})json",
                &tool_event) == ESP_OK,
            "agent tool with call_id parses") ||
        !Require(tool_event.call_id == "call_a", "agent tool call_id projection") ||
        !Require(
            wqn::ParseOpenCodeAgentFrame("agent.tool",
                                         R"json({"tool":"notebook.search","status":"done"})json",
                                         &tool_event) == ESP_OK,
            "agent tool without call_id parses") ||
        !Require(tool_event.call_id.empty(), "agent tool call_id is optional")) {
        return false;
    }

    // --- the ask's session is optional, and the router is what judges it ------
    //
    // A relay that predates the field still has to be answerable, so an absent
    // session is not a malformed frame: it answers on the attached session. Nor
    // does the parser drop a session it does not recognize -- the frame is
    // refused by the schema, but on the device a dropped ask is lost for good,
    // so the routing decision belongs at the reply POST, where the fallback and
    // the failure are both observable. Together these two keep `session_id` from
    // becoming a required field the device cannot do without.
    wqn::OpenCodeEvent session_event;
    if (!Require(
            wqn::ParseOpenCodeAgentFrame(
                "agent.permission",
                R"json({"permission_id":"prm_a","type":"bash","title":"运行命令"})json",
                &session_event) == ESP_OK,
            "agent permission without session_id parses") ||
        !Require(session_event.session_id.empty(),
                 "agent permission without session_id has no session") ||
        !Require(
            wqn::ParseOpenCodeAgentFrame(
                "agent.question",
                R"json({"question_id":"frm_a","title":"哪个？","options":[{"value":"a","label":"A"}]})json",
                &session_event) == ESP_OK,
            "agent question without session_id parses") ||
        !Require(session_event.session_id.empty(),
                 "agent question without session_id has no session") ||
        !Require(
            wqn::ParseOpenCodeAgentFrame(
                "agent.permission",
                R"json({"session_id":"../elsewhere","permission_id":"prm_a"})json",
                &session_event) == ESP_OK,
            "agent permission with a foreign session_id still parses")) {
        return false;
    }
    // ...and the reply falls back to the attached session rather than to the
    // foreign one, so the device keeps answering a relay it can no longer trust
    // to name the right session.
    if (!Require(
            wqn::OpenCodeReplySessionId(
                wqn::OpenCodeOutboundReply{
                    "prm_a", true, false, {}, "../elsewhere", {}},
                "ses_attached") == "ses_attached",
            "agent reply session falls back on a foreign id")) {
        return false;
    }

    // --- question without options: the abort-only ask ----------------------
    //
    // A form field with nothing to choose between projects to an EMPTY option
    // list, not to a malformed frame: the ask must still reach the UI so the
    // user can escape it (opencode_client.cpp states this as the contract). Only
    // a missing question_id makes the frame unanswerable.
    //
    // This block used to assert the opposite -- "a question frame with none is a
    // malformed frame" -- which 56c87bd invalidated when it made empty options
    // valid. The stale assertion kept the whole boot self-test red, which in turn
    // masked every check appended after it in the chain.
    std::string empty_options = kAgentQuestionStream;
    const size_t options_start = empty_options.find("\"options\": [");
    if (!Require(options_start != std::string::npos, "agent options mutation anchor")) {
        return false;
    }
    const size_t options_end = empty_options.find("]", options_start);
    if (!Require(options_end != std::string::npos, "agent options mutation end")) {
        return false;
    }
    empty_options.replace(options_start, options_end - options_start + 1, "\"options\": []");
    cJSON* frames = cJSON_Parse(empty_options.c_str());
    std::string question_data;
    if (cJSON_IsArray(frames)) {
        const cJSON* frame = cJSON_GetArrayItem(frames, 1);
        char* printed = cJSON_PrintUnformatted(
            cJSON_GetObjectItemCaseSensitive(frame, "data"));
        question_data = printed != nullptr ? printed : "";
        cJSON_free(printed);
    }
    cJSON_Delete(frames);
    if (!Require(
            wqn::ParseOpenCodeAgentFrame("agent.question", question_data, &unknown_event) ==
                ESP_OK,
            "agent question with no options parses as the abort-only ask") ||
        !Require(unknown_event.kind == wqn::OpenCodeEventKind::kQuestion,
                 "abort-only ask is still a question") ||
        !Require(unknown_event.question_options.empty(),
                 "abort-only ask carries no options")) {
        return false;
    }

    // --- question without an id: unanswerable, so refused -------------------
    //
    // The reply route needs the id, so arming an id-less ask would hold the
    // option bar for the rest of the run with no way to clear it. This is the
    // genuine negative case for the question frame.
    if (!Require(
            wqn::ParseOpenCodeAgentFrame(
                "agent.question",
                R"json({"session_id":"ses_a","title":"哪个？","options":[]})json",
                &unknown_event) == ESP_ERR_INVALID_RESPONSE,
            "agent question without an id is rejected")) {
        return false;
    }

    // --- permission without an id: unanswerable, so refused ------------------
    //
    // The reply route needs the id, so arming an id-less ask would hold the
    // option bar for the rest of the run with no way to clear it. This mirrors
    // the question case above: a malformed ask is dropped, not shown.
    if (!Require(
            wqn::ParseOpenCodeAgentFrame(
                "agent.permission",
                R"json({"type":"bash","title":"运行命令"})json",
                &unknown_event) == ESP_ERR_INVALID_RESPONSE,
            "agent permission without an id is rejected")) {
        return false;
    }

    // --- one frame past the byte cap is a broken stream ----------------------
    //
    // `extract()` clears the frame and returns kPartial when the accumulated
    // `data:` lines pass kMaxSseFrameBytes -- which is exactly what "need more
    // data" looks like, so the caller used to keep reading and could parse the
    // oversized frame's spliced tail as a real event. The sticky overflow flag
    // is what makes the drop visible.
    //
    // The lines are fed and extracted one at a time on purpose: feeding them
    // all first would trip the 16 KiB *line* cap (a different failure) before
    // the frame cap could be reached.
    {
        wqn::SseFrameBuffer frame_parser;
        std::string ev_name;
        uint64_t ev_id = 0;
        std::string ev_data;
        const std::string nine_k(9 * 1024, 'x');
        const char* event_line = "event: agent.text\n";
        const char* data_prefix = "data: ";
        std::string data_line = data_prefix;
        data_line += nine_k;
        data_line += "\n";

        if (!Require(frame_parser.feed(event_line, std::strlen(event_line)),
                     "sse overflow: event line feeds") ||
            !Require(frame_parser.extract(&ev_name, &ev_id, &ev_data) ==
                         wqn::SseFrameBuffer::FrameState::kPartial,
                     "sse overflow: event line stays partial") ||
            !Require(frame_parser.feed(data_line.data(), data_line.size()),
                     "sse overflow: first data line feeds") ||
            !Require(frame_parser.extract(&ev_name, &ev_id, &ev_data) ==
                         wqn::SseFrameBuffer::FrameState::kPartial,
                     "sse overflow: first data line stays partial") ||
            !Require(!frame_parser.overflowed(),
                     "sse overflow: under the cap is not flagged") ||
            !Require(frame_parser.feed(data_line.data(), data_line.size()),
                     "sse overflow: second data line feeds") ||
            !Require(frame_parser.extract(&ev_name, &ev_id, &ev_data) ==
                         wqn::SseFrameBuffer::FrameState::kPartial,
                     "sse overflow: dropped frame stays partial") ||
            !Require(frame_parser.overflowed(),
                     "sse overflow: dropped frame is flagged")) {
            return false;
        }
    }

    // --- history backfill --------------------------------------------------
    std::vector<wqn::OpenCodeHistoryMessage> messages;
    wqn::OpenCodeResult history_result;
    if (!Require(
            wqn::ParseOpenCodeHistoryBody(kAgentHistory, &messages, &history_result) == ESP_OK,
            "agent history parses") ||
        !Require(messages.size() == 5, "agent history message count") ||
        !Require(messages[0].role == "user", "agent history oldest first") ||
        !Require(messages[1].role == "assistant", "agent history assistant role") ||
        !Require(
            messages[1].thinking ==
                "先确认题目给出的条件是否足以使用洛必达法则，再决定是否需要分情况讨论。",
            "agent history thinking channel") ||
        !Require(
            messages[1].tools.size() == 1 && messages[1].tools[0].name == "notebook.search" &&
                messages[1].tools[0].status == "done" &&
                messages[1].tools[0].preview == "query=极限",
            "agent history tool projection") ||
        !Require(messages[0].tools.empty(), "agent history user row has no tools") ||
        !Require(
            messages[4].text == "好的，第二题是 1 的无穷次幂型，先取对数再求极限。",
            "agent history newest last")) {
        return false;
    }

    // `invalid/history-not-array.json`: a body the device cannot read as
    // messages is refused rather than rendered as an empty transcript.
    if (!Require(
            wqn::ParseOpenCodeHistoryBody(R"json({"data":{"messages":{}}})json", &messages,
                                          &history_result) == ESP_ERR_INVALID_RESPONSE,
            "agent history rejects non-array messages")) {
        return false;
    }

    // `invalid/history-too-large.json`: the manifest's `history_response_bytes`
    // bound is enforced by the parser and not only by the HTTP reader, so an
    // oversized backfill is a visible failure rather than a half-drawn
    // transcript.
    const std::string oversized(12 * 1024 + 1, 'x');
    if (!Require(
            wqn::ParseOpenCodeHistoryBody(oversized, &messages, &history_result) ==
                ESP_ERR_INVALID_SIZE,
            "agent history rejects oversized body")) {
        return false;
    }

    // --- session list, and the outcome field the picker reads ----------------
    //
    // [outcome-coverage] `outcome` had no coverage of any kind. It is the field
    // the picker's 运行中 marker is drawn from AND the field AgentRunInFlightLocked
    // reads to decide whether the device holds its sleep lease -- so the one
    // table with a power consequence was the one table nothing replayed. These
    // assertions go through the real row walk (ParseOpenCodeSessionsBody),
    // which exists now precisely so they can.
    {
        std::vector<wqn::OpenCodeSessionInfo> sessions;
        wqn::OpenCodeResult list_result;
        if (!Require(wqn::ParseOpenCodeSessionsBody(kAgentSessionsList, &sessions,
                                                    &list_result) == ESP_OK,
                     "agent session list parses") ||
            !Require(sessions.size() == 4, "agent session list row count") ||
            !Require(sessions[0].id == "ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F",
                     "agent session list first id") ||
            !Require(sessions[0].title == "考研数学 · 强化班错题整理",
                     "agent session list title") ||
            !Require(sessions[0].updated_at == 1758432000000LL,
                     "agent session list updatedAt") ||
            !Require(sessions[0].outcome == wqn::OpenCodeSessionOutcome::kRunning,
                     "agent session outcome running") ||
            !Require(sessions[1].outcome == wqn::OpenCodeSessionOutcome::kSucceeded,
                     "agent session outcome succeeded") ||
            !Require(sessions[2].outcome == wqn::OpenCodeSessionOutcome::kUnknown,
                     "agent session outcome unknown") ||
            // The relay that predates the field: absent is kUnknown, and the row
            // must still be offered. A device that dropped it would hide every
            // session an older gateway created.
            !Require(sessions[3].outcome == wqn::OpenCodeSessionOutcome::kUnknown,
                     "agent session absent outcome is unknown") ||
            !Require(sessions[3].title.empty(), "agent session absent title is empty")) {
            return false;
        }
        // The unrecognised value is not an error. One bad row costs a missing
        // marker; failing the request would cost the whole picker.
        if (!Require(wqn::ParseOpenCodeSessionsBody(kAgentSessionsBadOutcome, &sessions,
                                                    &list_result) == ESP_OK,
                     "agent session list accepts an unknown outcome") ||
            !Require(sessions.size() == 1, "agent unknown outcome keeps its row") ||
            !Require(sessions[0].outcome == wqn::OpenCodeSessionOutcome::kUnknown,
                     "agent unknown outcome maps to unknown")) {
            return false;
        }
        // The table itself, one call per value. The point of pinning it directly
        // rather than only through the fixture: the fixture proves the row walk,
        // and these prove the mapping, so a future edit that adds a value to the
        // enum and forgets the table fails here rather than on a device.
        if (!Require(wqn::ParseSessionOutcome("running") ==
                         wqn::OpenCodeSessionOutcome::kRunning &&
                     wqn::ParseSessionOutcome("succeeded") ==
                         wqn::OpenCodeSessionOutcome::kSucceeded &&
                     wqn::ParseSessionOutcome("interrupted") ==
                         wqn::OpenCodeSessionOutcome::kInterrupted &&
                     wqn::ParseSessionOutcome("failed") ==
                         wqn::OpenCodeSessionOutcome::kFailed &&
                     wqn::ParseSessionOutcome("unknown") ==
                         wqn::OpenCodeSessionOutcome::kUnknown &&
                     wqn::ParseSessionOutcome("") ==
                         wqn::OpenCodeSessionOutcome::kUnknown &&
                     wqn::ParseSessionOutcome("Running") ==
                         wqn::OpenCodeSessionOutcome::kUnknown &&
                     wqn::ParseSessionOutcome("running-maybe") ==
                         wqn::OpenCodeSessionOutcome::kUnknown,
                     "agent outcome table maps every value and only those")) {
            return false;
        }
        // A body that is not a session list is refused, not rendered as empty --
        // an empty picker and a network failure would look the same on screen.
        if (!Require(wqn::ParseOpenCodeSessionsBody(R"json({"data":{"sessions":{}}})json",
                                                   &sessions,
                                                   &list_result) ==
                         ESP_ERR_INVALID_RESPONSE,
                     "agent session list rejects non-array sessions")) {
            return false;
        }
    }

    // --- the question frame's size bound -------------------------------------
    //
    // [bounds] The manifest's `question_frame_bytes`. This is NOT a golden
    // conformant frame: the labels below are 1400 characters, over the schema's
    // 120, precisely to reach 10 KiB so the bound can be crossed at all.
    //
    // What is asserted CHANGED. This block used to require
    // ESP_ERR_INVALID_SIZE, on the reasoning that the bound was unreachable by
    // a conformant peer ("~3.7 KB at the very most"). That was measured in
    // ASCII only. `maxLength` counts code points and the wire is UTF-8, so the
    // worst schema-legal questionData is 3,673 B all-ASCII, 10,265 B with CJK
    // and 13,561 B with astral characters -- against a 10,240 B bound. CJK is
    // the ordinary case for this product. And refusing the frame dropped the
    // ask (DispatchAgentEvent logs and returns; it does not end the stream), so
    // the run continued with no reply ever POSTed and the user never saw the
    // question -- the exact outcome "an ask the user cannot dismiss" was
    // supposed to prevent, produced by the guard.
    //
    // So the frame is now parsed anyway, and this asserts that plus the two
    // things that make it safe: the options survive the over-bound parse, and
    // the ask is still answerable (its id is what the reply routes on). The
    // size assertion before the parse is what keeps the fixture honest: if the
    // construction ever stops clearing the bound, the self-test fails here
    // instead of quietly passing.
    {
        wqn::OpenCodeEvent oversized_question;
        std::string big_options;
        for (int i = 0; i < 8; ++i) {
            big_options += "{\"value\":\"v" + std::to_string(i) + "\",\"label\":\"";
            big_options.append(1400, 'x');
            big_options += "\"},";
        }
        big_options.pop_back();
        const std::string question_body =
            R"json({"session_id":"ses_01J8ZQ4K7V2N9X0M3B6C5D4E7F","question_id":"frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9G#0","title":"t","options":[)json" +
            big_options + "]}";
        if (!Require(question_body.size() > 10 * 1024,
                     "agent question fixture is over the bound") ||
            !Require(wqn::ParseOpenCodeAgentFrame("agent.question", question_body,
                                                  &oversized_question) == ESP_OK,
                     "agent question frame over the bound is parsed, not refused") ||
            !Require(oversized_question.kind ==
                         wqn::OpenCodeEventKind::kQuestion,
                     "agent over-bound question is still an ask") ||
            !Require(oversized_question.question_id ==
                         "frm_01J8ZQ5R8W3P1Y4N7C0D2E6F9G#0",
                     "agent over-bound question keeps the id the reply routes on") ||
            !Require(oversized_question.question_options.size() == 8,
                     "agent over-bound question keeps all eight options")) {
            return false;
        }
    }

    // --- the same bound, crossed by a frame the schema ALLOWS -----------------
    //
    // [bounds] The bug the oversized block above used to be testing for the
    // wrong reason. Its comment claimed the bound was unreachable by a
    // conformant peer, having measured only the ASCII worst case (3,673 B). It
    // is not: `maxLength` counts code points and the wire is UTF-8, so the worst
    // schema-legal questionData is 10,265 B with CJK and 13,561 B with astral
    // characters, against a 10,240 B bound.
    //
    // This frame is built at EXACTLY the schema's ceilings -- session_id 128
    // ASCII (the pattern forces it), question_id 128, title 160, 8 options of
    // value 256 + label 120 -- with a 3-byte character. It is schema-LEGAL, it
    // is 25 bytes over the bound, and the old code refused it with
    // ESP_ERR_INVALID_SIZE, which dropped the ask and stalled the run. For a
    // Chinese-language product this is the ordinary frame, not a hostile one.
    {
        wqn::OpenCodeEvent cjk_question;
        // One UTF-8 encoded CJK character (3 bytes) as a STRING literal. A
        // narrow char literal would be a multi-character constant -- the
        // compiler is happy to fold the three bytes into one int and then
        // truncate it, which is how the first version of this block built a
        // string of 0xAD.
        const char kCjkUnit[] = "\u4e2d";
        const auto kCjkRepeat = [&kCjkUnit](int count) {
            std::string out;
            out.reserve(static_cast<size_t>(count) * 3);
            for (int i = 0; i < count; ++i) {
                out += kCjkUnit;
            }
            return out;
        };
        const std::string kCjkQuestionId = kCjkRepeat(128);
        const std::string kCjkTitle = kCjkRepeat(160);
        const std::string kCjkValue = kCjkRepeat(256);
        const std::string kCjkLabel = kCjkRepeat(120);
        std::string cjk_options;
        for (int i = 0; i < 8; ++i) {
            cjk_options += "{\"value\":\"" + kCjkValue + "\",\"label\":\"" +
                           kCjkLabel + "\"},";
        }
        cjk_options.pop_back();
        const std::string cjk_question_body =
            "{\"session_id\":\"ses_" + std::string(124, 'a') + "\",\"question_id\":\"" +
            kCjkQuestionId + "\",\"title\":\"" + kCjkTitle + "\",\"options\":[" +
            cjk_options + "]}";
        if (!Require(cjk_question_body.size() > 10 * 1024,
                     "agent CJK question fixture is over the bound") ||
            !Require(cjk_question_body.size() < 16 * 1024,
                     "agent CJK question fixture still fits the SSE budget") ||
            !Require(wqn::ParseOpenCodeAgentFrame("agent.question", cjk_question_body,
                                                  &cjk_question) == ESP_OK,
                     "agent schema-legal CJK question is parsed, not refused") ||
            !Require(cjk_question.question_id == kCjkQuestionId,
                     "agent CJK question keeps its 128-char id") ||
            !Require(cjk_question.text == kCjkTitle,
                     "agent CJK question keeps its 160-char title") ||
            !Require(cjk_question.question_options.size() == 8,
                     "agent CJK question keeps all eight options") ||
            !Require(cjk_question.question_options[0].label == kCjkLabel,
                     "agent CJK question keeps its 120-char label")) {
            return false;
        }
    }

    // --- run request idempotency key: 16 lowercase hex chars ----------------
    //
    // The schema carries the pattern but nothing in the firmware validates a
    // request body, so the shape is pinned here by hand -- against the fixture
    // and against the generator that actually mints the ids the run route
    // sends. An uppercase or short id would be a 422 the device could not
    // explain.
    cJSON* run_request = cJSON_ParseWithLength(
        kAgentRunRequestWithId, sizeof(kAgentRunRequestWithId) - 1);
    if (!Require(run_request != nullptr, "agent run request fixture parses")) {
        return false;
    }
    const cJSON* fixture_id =
        cJSON_GetObjectItemCaseSensitive(run_request, "request_id");
    const auto is_run_request_id = [](const char* value) {
        if (value == nullptr || std::strlen(value) != 16) {
            return false;
        }
        for (const char* cursor = value; *cursor != '\0'; ++cursor) {
            const bool hex = (*cursor >= '0' && *cursor <= '9') ||
                             (*cursor >= 'a' && *cursor <= 'f');
            if (!hex) {
                return false;
            }
        }
        return true;
    };
    const bool fixture_id_ok = Require(
        cJSON_IsString(fixture_id) && is_run_request_id(fixture_id->valuestring),
        "agent run request fixture id is 16 hex chars");
    cJSON_Delete(run_request);
    const std::string minted_id = wqn::GenerateRequestId();
    if (!fixture_id_ok ||
        !Require(
            is_run_request_id(minted_id.c_str()),
            "agent generated run request id is 16 hex chars")) {
        return false;
    }

    return true;
}
#endif  // CONFIG_WQN_AGENT_ENABLE

}  // namespace

namespace wqn {

bool RunStorageRestartContractSelfTest()
{
    // Schema restart must not instantiate page fixtures or touch their storage
    // adapters before normal services start. These checks use fixed in-memory
    // protocol inputs and request/response codecs only.
    return CheckV3ControlContract() && CheckWordStudyV1Contract() && CheckProblemStudyV1Contract();
}

bool RunContractFixtureSelfTest()
{
    bool contract_ok =
        CheckPollPaired() &&
        CheckPollNoPending() &&
        CheckPollAlreadyPaired() &&
        CheckTodoList() &&
        CheckTodoComplete() &&
        CheckAiTodoActions() &&
        CheckAiWordActions() &&
        CheckUnauthorizedError() &&
        RunStorageRestartContractSelfTest() &&
        CheckAiStreamHttpFailures() &&
        CheckMarkdownLayout() &&
        CheckRtcTimekeepConversions() &&
#if CONFIG_WQN_AGENT_ENABLE
        CheckAgentGatewayV0Contract() &&
#endif
        RunTimeAppStateSelfTest() &&
        RunWordPageStateSelfTest() &&
        RunNotePageStateSelfTest() &&
        RunProblemPageStateSelfTest();

    // [ui-gates] Runs OUTSIDE the && chain on purpose. The chain short-circuits
    // on the first failing contract check, and one contract fixture was already
    // red on the agent gateway, so a gate assertion appended to the end was
    // never reached -- the §4.2 acceptance tests were silent on exactly the
    // device that needed them. A red contract must not hide a red gate.
    const bool gates_ok = RunUiGateSelfTest();
    const bool ok = contract_ok && gates_ok;

    if (ok) {
        ESP_LOGI(kTag, "contract fixture self-test passed");
    }
    return ok;
}

}  // namespace wqn
