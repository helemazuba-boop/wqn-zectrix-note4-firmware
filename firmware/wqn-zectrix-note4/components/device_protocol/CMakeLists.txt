idf_component_register(
    SRCS
        "claim_crypto.cpp"
        "v3.cpp"
        "word_study.cpp"
        "note_study.cpp"
        "problem_study.cpp"
        "outbox_receipts.cpp"
        "outbox_recovery_context.cpp"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_system
        json
        mbedtls
)

set(WQN_DEVICE_CONTROL_CONTRACT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../contracts/device-control-v3")
set(WQN_DEVICE_CONTROL_SCHEMA
    "${WQN_DEVICE_CONTROL_CONTRACT_DIR}/device-control-v3.schema.json")
set(WQN_DEVICE_CONTROL_MANIFEST
    "${WQN_DEVICE_CONTROL_CONTRACT_DIR}/manifest.json")
file(SHA256 "${WQN_DEVICE_CONTROL_SCHEMA}" WQN_DEVICE_CONTROL_SCHEMA_SHA256)
file(READ "${WQN_DEVICE_CONTROL_MANIFEST}" WQN_DEVICE_CONTROL_MANIFEST_JSON)
string(JSON WQN_DEVICE_CONTROL_MANIFEST_SHA256
    GET "${WQN_DEVICE_CONTROL_MANIFEST_JSON}" schema_sha256)
if(NOT WQN_DEVICE_CONTROL_SCHEMA_SHA256 STREQUAL WQN_DEVICE_CONTROL_MANIFEST_SHA256)
    message(FATAL_ERROR
        "device-control-v3 schema hash mismatch: actual=${WQN_DEVICE_CONTROL_SCHEMA_SHA256} "
        "manifest=${WQN_DEVICE_CONTROL_MANIFEST_SHA256}")
endif()

target_compile_definitions(
    ${COMPONENT_LIB}
    PUBLIC WQN_DEVICE_CONTROL_SCHEMA_SHA256="${WQN_DEVICE_CONTROL_SCHEMA_SHA256}"
)

set(WQN_WORD_STUDY_CONTRACT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../contracts/word-study-v1")
set(WQN_WORD_STUDY_SCHEMA
    "${WQN_WORD_STUDY_CONTRACT_DIR}/word-study-v1.schema.json")
set(WQN_WORD_STUDY_MANIFEST
    "${WQN_WORD_STUDY_CONTRACT_DIR}/manifest.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WQN_WORD_STUDY_SCHEMA}"
    "${WQN_WORD_STUDY_MANIFEST}")
file(SHA256 "${WQN_WORD_STUDY_SCHEMA}" WQN_WORD_STUDY_SCHEMA_SHA256)
file(READ "${WQN_WORD_STUDY_MANIFEST}" WQN_WORD_STUDY_MANIFEST_JSON)
string(JSON WQN_WORD_STUDY_MANIFEST_SHA256
    GET "${WQN_WORD_STUDY_MANIFEST_JSON}" schema_sha256)
if(NOT WQN_WORD_STUDY_SCHEMA_SHA256 STREQUAL WQN_WORD_STUDY_MANIFEST_SHA256)
    message(FATAL_ERROR
        "word-study-v1 schema hash mismatch: actual=${WQN_WORD_STUDY_SCHEMA_SHA256} "
        "manifest=${WQN_WORD_STUDY_MANIFEST_SHA256}")
endif()

target_compile_definitions(
    ${COMPONENT_LIB}
    PUBLIC WQN_WORD_STUDY_SCHEMA_SHA256="${WQN_WORD_STUDY_SCHEMA_SHA256}"
)

set(WQN_NOTE_STUDY_CONTRACT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../contracts/note-study-v1")
set(WQN_NOTE_STUDY_SCHEMA
    "${WQN_NOTE_STUDY_CONTRACT_DIR}/note-study-v1.schema.json")
set(WQN_NOTE_STUDY_MANIFEST
    "${WQN_NOTE_STUDY_CONTRACT_DIR}/manifest.json")
file(SHA256 "${WQN_NOTE_STUDY_SCHEMA}" WQN_NOTE_STUDY_SCHEMA_SHA256)
file(READ "${WQN_NOTE_STUDY_MANIFEST}" WQN_NOTE_STUDY_MANIFEST_JSON)
string(JSON WQN_NOTE_STUDY_MANIFEST_SHA256
    GET "${WQN_NOTE_STUDY_MANIFEST_JSON}" schema_sha256)
if(NOT WQN_NOTE_STUDY_SCHEMA_SHA256 STREQUAL WQN_NOTE_STUDY_MANIFEST_SHA256)
    message(FATAL_ERROR
        "note-study-v1 schema hash mismatch: actual=${WQN_NOTE_STUDY_SCHEMA_SHA256} "
        "manifest=${WQN_NOTE_STUDY_MANIFEST_SHA256}")
endif()

target_compile_definitions(
    ${COMPONENT_LIB}
    PUBLIC WQN_NOTE_STUDY_SCHEMA_SHA256="${WQN_NOTE_STUDY_SCHEMA_SHA256}"
)

set(WQN_PROBLEM_STUDY_CONTRACT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../contracts/problem-study-v1")
set(WQN_PROBLEM_STUDY_SCHEMA
    "${WQN_PROBLEM_STUDY_CONTRACT_DIR}/problem-study-v1.schema.json")
set(WQN_PROBLEM_STUDY_MANIFEST
    "${WQN_PROBLEM_STUDY_CONTRACT_DIR}/manifest.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WQN_PROBLEM_STUDY_SCHEMA}"
    "${WQN_PROBLEM_STUDY_MANIFEST}")
file(SHA256 "${WQN_PROBLEM_STUDY_SCHEMA}" WQN_PROBLEM_STUDY_SCHEMA_SHA256)
file(READ "${WQN_PROBLEM_STUDY_MANIFEST}" WQN_PROBLEM_STUDY_MANIFEST_JSON)
string(JSON WQN_PROBLEM_STUDY_MANIFEST_SHA256
    GET "${WQN_PROBLEM_STUDY_MANIFEST_JSON}" schema_sha256)
if(NOT WQN_PROBLEM_STUDY_SCHEMA_SHA256 STREQUAL WQN_PROBLEM_STUDY_MANIFEST_SHA256)
    message(FATAL_ERROR
        "problem-study-v1 schema hash mismatch: actual=${WQN_PROBLEM_STUDY_SCHEMA_SHA256} "
        "manifest=${WQN_PROBLEM_STUDY_MANIFEST_SHA256}")
endif()

target_compile_definitions(
    ${COMPONENT_LIB}
    PUBLIC WQN_PROBLEM_STUDY_SCHEMA_SHA256="${WQN_PROBLEM_STUDY_SCHEMA_SHA256}"
)

# [agent] The Agent gateway contract is the one whose parser lives in `main`
# rather than in this component, so it was also the one contract without a
# build-time hash gate -- a schema change could drift silently against the
# parser. CONFIGURE_DEPENDS matters more here than for the others: the agent
# schema is the one being actively edited, and without it only a fresh configure
# would notice.
set(WQN_AGENT_GATEWAY_CONTRACT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../contracts/agent-gateway-v0")
set(WQN_AGENT_GATEWAY_SCHEMA
    "${WQN_AGENT_GATEWAY_CONTRACT_DIR}/agent-gateway-v0.schema.json")
set(WQN_AGENT_GATEWAY_MANIFEST
    "${WQN_AGENT_GATEWAY_CONTRACT_DIR}/manifest.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WQN_AGENT_GATEWAY_SCHEMA}"
    "${WQN_AGENT_GATEWAY_MANIFEST}"
    "${WQN_AGENT_GATEWAY_CONTRACT_DIR}/README.md")
file(SHA256 "${WQN_AGENT_GATEWAY_SCHEMA}" WQN_AGENT_GATEWAY_SCHEMA_SHA256)
file(READ "${WQN_AGENT_GATEWAY_MANIFEST}" WQN_AGENT_GATEWAY_MANIFEST_JSON)
string(JSON WQN_AGENT_GATEWAY_MANIFEST_SHA256
    GET "${WQN_AGENT_GATEWAY_MANIFEST_JSON}" schema_sha256)
if(NOT WQN_AGENT_GATEWAY_SCHEMA_SHA256 STREQUAL WQN_AGENT_GATEWAY_MANIFEST_SHA256)
    message(FATAL_ERROR
        "agent-gateway-v0 schema hash mismatch: actual=${WQN_AGENT_GATEWAY_SCHEMA_SHA256} "
        "manifest=${WQN_AGENT_GATEWAY_MANIFEST_SHA256}")
endif()

target_compile_definitions(
    ${COMPONENT_LIB}
    PUBLIC WQN_AGENT_GATEWAY_SCHEMA_SHA256="${WQN_AGENT_GATEWAY_SCHEMA_SHA256}"
)

set(WQN_OUTBOX_DIR "${CMAKE_CURRENT_LIST_DIR}/../../contracts/outbox-reconciliation-v1")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WQN_OUTBOX_DIR}/manifest.json"
    "${WQN_OUTBOX_DIR}/outbox-reconciliation-v1.schema.json"
    "${WQN_OUTBOX_DIR}/http-source-binding-fixtures.json")
file(READ "${WQN_OUTBOX_DIR}/manifest.json" WQN_OUTBOX_MANIFEST)
file(SHA256 "${WQN_OUTBOX_DIR}/outbox-reconciliation-v1.schema.json" WQN_OUTBOX_SCHEMA_SHA256)
string(JSON WQN_OUTBOX_EXPECTED GET "${WQN_OUTBOX_MANIFEST}" schema_sha256)
if(NOT WQN_OUTBOX_SCHEMA_SHA256 STREQUAL WQN_OUTBOX_EXPECTED)
    message(FATAL_ERROR "outbox receipt schema hash mismatch")
endif()
file(SHA256 "${WQN_OUTBOX_DIR}/http-source-binding-fixtures.json" WQN_OUTBOX_HTTP_SHA256)
string(JSON WQN_OUTBOX_HTTP_EXPECTED GET "${WQN_OUTBOX_MANIFEST}"
    optional_http_profiles outbox-source-mac-v1 fixtures_sha256)
if(NOT WQN_OUTBOX_HTTP_SHA256 STREQUAL WQN_OUTBOX_HTTP_EXPECTED)
    message(FATAL_ERROR "outbox receipt source binding fixture hash mismatch")
endif()
target_compile_definitions(${COMPONENT_LIB}
    PUBLIC WQN_OUTBOX_RECEIPTS_SCHEMA_SHA256="${WQN_OUTBOX_SCHEMA_SHA256}")

set(WQN_RECOVERY_CONTEXT_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../contracts/outbox-recovery-context-v1")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${WQN_RECOVERY_CONTEXT_DIR}/manifest.json"
    "${WQN_RECOVERY_CONTEXT_DIR}/request.schema.json"
    "${WQN_RECOVERY_CONTEXT_DIR}/data.schema.json"
    "${WQN_RECOVERY_CONTEXT_DIR}/pages.json")
file(READ "${WQN_RECOVERY_CONTEXT_DIR}/manifest.json" WQN_RECOVERY_CONTEXT_MANIFEST)
foreach(file IN ITEMS request.schema.json data.schema.json pages.json)
    file(SHA256 "${WQN_RECOVERY_CONTEXT_DIR}/${file}" actual)
    string(JSON expected GET "${WQN_RECOVERY_CONTEXT_MANIFEST}" "${file}")
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "outbox recovery context contract hash mismatch: ${file}")
    endif()
endforeach()
