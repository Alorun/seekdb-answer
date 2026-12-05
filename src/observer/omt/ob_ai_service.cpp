/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define USING_LOG_PREFIX SERVER_OMT
#include "ob_ai_service.h"
#include "observer/ai_service/ob_ai_service_executor.h"
#include "sql/privilege_check/ob_ai_model_priv_util.h"
#include "sql/session/ob_sql_session_info.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/engine/expr/ob_expr_uuid.h"
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_utils.h"
#include "lib/container/ob_array_wrap.h"
#include "observer/ob_inner_sql_connection.h"
#include "share/schema/ob_schema_getter_guard.h"
#include "share/schema/ob_latest_schema_guard.h"
#include "share/schema/ob_table_schema.h"
#include "share/schema/ob_schema_utils.h"
#include "share/schema/ob_ai_column_schema.h"
#include "share/inner_table/ob_inner_table_schema_constants.h"
#include "rust/config.h"
#include "lib/string/ob_sql_string.h"
#include <algorithm>
#include <cctype>

using namespace oceanbase::share;
using namespace oceanbase::common;
namespace oceanbase
{
namespace omt
{

namespace
{

static const int64_t AI_WORKER_RECOVERY_SCAN_US = 60 * 1000 * 1000;
static const int64_t AI_WORKER_ERROR_BACKOFF_US = 10 * 1000;
static const int64_t AI_WORKER_BATCH_TASK_COUNT = 256;
static const int64_t AI_WORKER_MAX_INPUT_BYTES = 3 * 1024 * 1024;
static const int64_t AI_WORKER_MAX_BATCH_INPUT_BYTES = 8 * 1024 * 1024;
static const int64_t AI_WORKER_LEASE_SECONDS = 300;
static const int64_t AI_WORKER_MIN_THREAD_COUNT = 1;
static const int64_t AI_WORKER_MAX_THREAD_COUNT = 64;
static const int64_t AI_WORKER_MAX_RESULT_HEX_BYTES = 32 * 1024 * 1024;
static const int64_t AI_WORKER_METADATA_QUERY_TIMEOUT_US = 1000 * 1000;

static const char *AI_TASK_TABLE_ID = "table_id";
static const char *AI_TASK_REQUEST_ID = "request_id";
static const char *AI_TASK_STATE = "state";
static const char *AI_TASK_RETRY_COUNT = "retry_count";
static const char *AI_TASK_ELIGIBLE_TS = "eligible_ts";
static const char *AI_TASK_LEASE_TOKEN = "lease_token";
static const char *AI_TASK_LAST_ERROR_CODE = "last_error_code";
static const char *AI_TASK_LAST_ERROR_MESSAGE = "last_error_message";
static const char *AI_TASK_GMT_MODIFIED = "gmt_modified";

struct ObAIWorkerTaskResult
{
  ObAIWorkerTaskResult()
      : column_id_(OB_INVALID_ID), stale_(false), schema_(NULL), retry_count_(0), eval_ret_(OB_SUCCESS), result_hex_()
  {}
  uint64_t column_id_;
  bool stale_;
  const schema::ObAIColumnSchema *schema_;
  int64_t retry_count_;
  int eval_ret_;
  ObString result_hex_;
  AIEmbeddingInput input_;
  ObString model_name_;
  int64_t dimension_ = 0;
  bool evaluated_ = false;
  bool result_is_null_ = true;
  TO_STRING_KV(KP_(schema), K_(retry_count), K_(eval_ret),
               "result_hex_length", result_hex_.length());
};

struct AIWorkerTaskGroup
{
  uint64_t table_id_ = OB_INVALID_ID;
  ObString rowkey_predicate_;
  ObString request_hex_;
  const schema::ObTableSchema *base_schema_ = nullptr;
  const schema::ObDatabaseSchema *database_schema_ = nullptr;
  int64_t task_begin_ = 0;
  int64_t task_end_ = 0;
  bool stale_ = false;
};

int append_ai_identifier(ObSqlString &sql, const ObString &identifier)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(sql.append("`"))) {
    LOG_WARN("failed to append identifier prefix", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < identifier.length(); ++i) {
    if ('`' == identifier.ptr()[i]) {
      if (OB_FAIL(sql.append("``"))) {
        LOG_WARN("failed to escape identifier", K(ret), K(identifier));
      }
    } else if (OB_FAIL(sql.append(identifier.ptr() + i, 1))) {
      LOG_WARN("failed to append identifier", K(ret), K(identifier));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(sql.append("`"))) {
    LOG_WARN("failed to append identifier suffix", K(ret));
  }
  return ret;
}

int append_ai_qualified_table(ObSqlString &sql,
                              const ObString &database_name,
                              const ObString &table_name)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(append_ai_identifier(sql, database_name))) {
    LOG_WARN("failed to append database identifier", K(ret), K(database_name));
  } else if (OB_FAIL(sql.append("."))) {
    LOG_WARN("failed to append qualified table delimiter", K(ret));
  } else if (OB_FAIL(append_ai_identifier(sql, table_name))) {
    LOG_WARN("failed to append table identifier", K(ret), K(table_name));
  }
  return ret;
}

int append_ai_task_table(ObSqlString &sql)
{
  return append_ai_qualified_table(
      sql, ObString::make_string(OB_SYS_DATABASE_NAME),
      ObString::make_string(OB_ALL_AI_COLUMN_TASK_TNAME));
}

bool is_ai_hex_string(const ObString &value, const int64_t expected_len)
{
  bool valid = value.length() == expected_len;
  for (int64_t i = 0; valid && i < value.length(); ++i) {
    const char c = value.ptr()[i];
    valid = ('0' <= c && c <= '9')
        || ('a' <= c && c <= 'f')
        || ('A' <= c && c <= 'F');
  }
  return valid;
}

bool is_ai_hex_value(const ObString &value)
{
  bool valid = 0 == value.length() % 2;
  for (int64_t i = 0; valid && i < value.length(); ++i) {
    const char c = value.ptr()[i];
    valid = ('0' <= c && c <= '9')
        || ('a' <= c && c <= 'f')
        || ('A' <= c && c <= 'F');
  }
  return valid;
}

int generate_ai_lease_id(char (&lease_hex)[33])
{
  int ret = OB_SUCCESS;
  char uuid[sql::UuidCommon::LENGTH_UUID + 1] = {'\0'};
  int64_t pos = 0;
  if (OB_FAIL(sql::ObExprUuid::gen_server_uuid(
          uuid, sql::UuidCommon::LENGTH_UUID))) {
    LOG_WARN("failed to generate AI worker lease UUID", K(ret));
  } else {
    for (int64_t i = 0; i < sql::UuidCommon::LENGTH_UUID; ++i) {
      if ('-' != uuid[i]) {
        if (pos >= 32) {
          ret = OB_ERR_UNEXPECTED;
          break;
        }
        lease_hex[pos++] = uuid[i];
      }
    }
    if (OB_SUCC(ret) && 32 != pos) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI worker lease UUID has unexpected length", K(ret), K(pos));
    } else if (OB_SUCC(ret)) {
      lease_hex[pos] = '\0';
    }
  }
  return ret;
}

int append_ai_task_group_predicate(ObSqlString &sql,
                                   const uint64_t table_id,
                                   const ObString &request_hex)
{
  int ret = OB_SUCCESS;
  if (!is_ai_hex_string(request_hex, 32)) {
    ret = OB_INVALID_ARGUMENT;
    LOG_WARN("invalid AI task request id", K(ret), K(request_hex));
  } else if (OB_FAIL(sql.append_fmt("`%s` = %lu AND `%s` = X'%.*s'",
                                    AI_TASK_TABLE_ID, table_id,
                                    AI_TASK_REQUEST_ID,
                                    request_hex.length(),
                                    request_hex.ptr()))) {
    LOG_WARN("failed to append AI task group predicate", K(ret));
  }
  return ret;
}

int finish_ai_worker_transaction(observer::ObInnerSQLConnection &conn,
                                 const int work_ret)
{
  int ret = work_ret;
  if (OB_SUCCESS == work_ret) {
    if (OB_FAIL(conn.commit())) {
      LOG_WARN("failed to commit AI worker transaction", K(ret));
    }
  } else {
    const int rollback_ret = conn.rollback();
    if (OB_SUCCESS != rollback_ret) {
      LOG_WARN("failed to rollback AI worker transaction", K(rollback_ret),
               K(work_ret));
    }
  }
  return ret;
}

// Read bounded ranges of the (state, eligible_ts) schedule index, including
// the first future deadline for retry and lease recovery.
int find_ai_task_candidates(observer::ObInnerSQLConnection &conn,
                            ObIAllocator &allocator,
                            ObIArray<AIWorkerTaskGroup> &groups,
                            int64_t &next_wait_us)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  const schema::ObAIColumnTaskState states[] = {
      schema::AI_COLUMN_TASK_STATE_PENDING,
      schema::AI_COLUMN_TASK_STATE_RETRY,
      schema::AI_COLUMN_TASK_STATE_RUNNING};
  OZ(sql.append("SELECT table_id, HEX(request_id),"
                " TIMESTAMPDIFF(MICROSECOND, NOW(6), eligible_ts) FROM ("));
  for (int64_t i = 0; OB_SUCC(ret) && i < static_cast<int64_t>(ARRAYSIZEOF(states)); ++i) {
    OZ(sql.append(i == 0 ? "(" : " UNION ALL ("));
    OZ(sql.append("SELECT table_id, request_id, column_id, eligible_ts FROM "));
    OZ(append_ai_task_table(sql));
    OZ(sql.append_fmt(" WHERE state = %d"
                      " ORDER BY eligible_ts, table_id, request_id, column_id LIMIT %ld)",
                      static_cast<int>(states[i]), AI_WORKER_BATCH_TASK_COUNT));
  }
  OZ(sql.append_fmt(") candidates ORDER BY eligible_ts, table_id, request_id, column_id LIMIT %ld",
                    AI_WORKER_BATCH_TASK_COUNT));
  if (OB_SUCC(ret)) {
    ObISQLClient::ReadResult rows;
    sqlclient::ObMySQLResult *result = nullptr;
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
      LOG_WARN("failed to scan scheduled AI tasks", K(ret));
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      while (OB_SUCC(ret) && OB_SUCC(ret = result->next())) {
        AIWorkerTaskGroup group;
        int64_t table_id = 0;
        int64_t wait_us = 0;
        ObString request;
        if (OB_FAIL(result->get_int(2, wait_us))) {
        } else if (wait_us > 0) {
          next_wait_us = std::min(next_wait_us, wait_us);
          break;
        } else if (OB_FAIL(result->get_int(int64_t{0}, table_id))) {
        } else if (OB_FAIL(result->get_varchar(1, request))) {
        } else if (table_id <= 0 || !is_ai_hex_string(request, 32)) {
          ret = OB_ERR_UNEXPECTED;
        } else {
          group.table_id_ = static_cast<uint64_t>(table_id);
          bool seen = false;
          for (int64_t i = 0; !seen && i < groups.count(); ++i) {
            seen = groups.at(i).table_id_ == group.table_id_
                && groups.at(i).request_hex_ == request;
          }
          if (!seen) {
            OZ(ob_write_string(allocator, request, group.request_hex_));
            OZ(groups.push_back(group));
          }
        }
      }
      if (ret == OB_ITER_END) {
        ret = OB_SUCCESS;
      }
    }
  }
  return ret;
}

int append_ai_group_keys(ObSqlString &sql, const ObIArray<AIWorkerTaskGroup> &groups)
{
  int ret = OB_SUCCESS;
  OZ(sql.append("(table_id, request_id) IN ("));
  for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
    const AIWorkerTaskGroup &group = groups.at(i);
    OZ(sql.append_fmt("%s(%lu, X'%.*s')", i == 0 ? "" : ", ",
                      group.table_id_, group.request_hex_.length(), group.request_hex_.ptr()));
  }
  OZ(sql.append(")"));
  return ret;
}

int claim_ai_task_groups(observer::ObInnerSQLConnection &conn,
                         const ObIArray<AIWorkerTaskGroup> &groups,
                        const char *lease_hex,
                        bool &claimed)
{
  int ret = OB_SUCCESS;
  int work_ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  claimed = false;
  if (OB_ISNULL(lease_hex)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(sql.append("UPDATE "))) {
    LOG_WARN("failed to start AI task claim SQL", K(ret));
  } else if (OB_FAIL(append_ai_task_table(sql))) {
    LOG_WARN("failed to append centralized AI task table", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " SET `%s` = %d, `%s` = X'%s',"
                 " `%s` = DATE_ADD(NOW(6), INTERVAL %ld SECOND),"
                 " `%s` = NOW(6) WHERE ",
                 AI_TASK_STATE,
                 static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING),
                 AI_TASK_LEASE_TOKEN, lease_hex,
                 AI_TASK_ELIGIBLE_TS, AI_WORKER_LEASE_SECONDS,
                 AI_TASK_GMT_MODIFIED))) {
    LOG_WARN("failed to append AI task claim values", K(ret));
  } else {
    OZ(append_ai_group_keys(sql, groups));
    OZ(sql.append_fmt(" AND eligible_ts <= NOW(6) AND state IN (%d, %d, %d)",
                      static_cast<int>(schema::AI_COLUMN_TASK_STATE_PENDING),
                      static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                      static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING)));
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI task claim transaction", K(ret));
  } else if (OB_SUCC(ret)) {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_write(sql.string(), affected_rows))) {
      LOG_WARN("failed to claim AI task group", K(ret), K(sql));
    } else {
      claimed = affected_rows > 0;
    }
    work_ret = ret;
    ret = finish_ai_worker_transaction(conn, work_ret);
    if (OB_FAIL(ret)) {
      claimed = false;
    }
  }
  return ret;
}

int release_ai_task_groups(observer::ObInnerSQLConnection &conn,
                           const ObIArray<AIWorkerTaskGroup> &groups,
                           const char *lease_hex)
{
  int ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  OZ(sql.append("UPDATE "));
  OZ(append_ai_task_table(sql));
  OZ(sql.append_fmt(" SET state = %d, lease_token = NULL,"
                    " eligible_ts = DATE_ADD(NOW(6), INTERVAL 1 SECOND), gmt_modified = NOW(6)"
                    " WHERE lease_token = X'%s' AND ",
                    static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY), lease_hex));
  OZ(append_ai_group_keys(sql, groups));
  if (OB_SUCC(ret) && OB_SUCC(ret = conn.start_transaction())) {
    conn.get_session().set_table_name_hidden(false);
    ret = conn.execute_write(sql.string(), affected_rows);
    ret = finish_ai_worker_transaction(conn, ret);
  }
  return ret;
}

int fetch_claimed_ai_tasks(observer::ObInnerSQLConnection &conn,
                           ObIAllocator &allocator,
                           const char *lease_hex,
                           ObIArray<AIWorkerTaskGroup> &groups,
                           ObIArray<ObAIWorkerTaskResult> &tasks)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  OZ(sql.append("SELECT table_id, HEX(request_id), column_id, spec_version,"
                " retry_count, rowkey_predicate FROM "));
  OZ(append_ai_task_table(sql));
  OZ(sql.append(" WHERE "));
  OZ(append_ai_group_keys(sql, groups));
  OZ(sql.append_fmt(" AND state = %d AND lease_token = X'%s'"
                    " ORDER BY table_id, request_id, column_id",
                    static_cast<int>(schema::AI_COLUMN_TASK_STATE_RUNNING), lease_hex));
  if (OB_SUCC(ret)) {
    ObISQLClient::ReadResult rows;
    sqlclient::ObMySQLResult *result = nullptr;
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      while (OB_SUCC(ret) && OB_SUCC(ret = result->next())) {
        int64_t table_id = 0;
        ObString request;
        OZ(result->get_int(int64_t{0}, table_id));
        OZ(result->get_varchar(1, request));
        for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
          AIWorkerTaskGroup &group = groups.at(i);
          if (group.table_id_ != static_cast<uint64_t>(table_id) || group.request_hex_ != request) {
            continue;
          }
          if (!group.stale_ && OB_NOT_NULL(group.database_schema_)) {
            ObAIWorkerTaskResult task;
            int64_t column_id = 0;
            int64_t spec_version = 0;
            OZ(result->get_int(2, column_id));
            OZ(result->get_int(3, spec_version));
            OZ(result->get_int(4, task.retry_count_));
            if (OB_SUCC(ret)) {
              task.column_id_ = static_cast<uint64_t>(column_id);
              task.schema_ = group.base_schema_->get_ai_column_schema(task.column_id_);
              task.stale_ = OB_ISNULL(task.schema_) || task.schema_->get_spec_version() != spec_version;
              if (group.task_end_ == 0) {
                ObString predicate;
                OZ(result->get_varchar(5, predicate));
                OZ(ob_write_string(allocator, predicate, group.rowkey_predicate_));
                group.task_begin_ = tasks.count();
              }
              OZ(tasks.push_back(task));
              group.task_end_ = tasks.count();
            }
          }
          break;
        }
      }
      if (ret == OB_ITER_END) {
        ret = OB_SUCCESS;
      }
    }
  }
  return ret;
}

// Resolver-validated AI_EMBED definitions have one root function. Project
// its arguments through JSON_ARRAY, preserving JSON objects and SQL strings
// while using the database to evaluate the original dependency expression.
ObString embedding_arguments(const ObString &expression)
{
  const ObString trimmed = expression.trim();
  const ObString name("ai_embed");
  const ObString prefix(name.length(), trimmed.ptr());
  ObString arguments;
  if (trimmed.length() > name.length() && prefix.case_compare(name) == 0) {
    int64_t i = name.length();
    while (i < trimmed.length() && std::isspace(static_cast<unsigned char>(trimmed.ptr()[i]))) {
      ++i;
    }
    if (i < trimmed.length() && trimmed.ptr()[i] == '(') {
      arguments.assign_ptr(trimmed.ptr() + i, trimmed.length() - i);
    }
  }
  return arguments;
}

int read_embedding_arguments(ObIAllocator &allocator, const ObString &json,
                             ObAIWorkerTaskResult &task)
{
  int ret = OB_SUCCESS;
  ObIJsonBase *root = nullptr;
  ObIJsonBase *model = nullptr;
  ObIJsonBase *input = nullptr;
  ObIJsonBase *dimension = nullptr;
  if (OB_FAIL(ObJsonBaseFactory::get_json_base(
                 &allocator, json, ObJsonInType::JSON_TEXT, root))) {
  } else if (OB_ISNULL(root) || root->json_type() != ObJsonNodeType::J_ARRAY
             || (root->element_count() != 2 && root->element_count() != 3)
             || OB_ISNULL(model = ObAIFuncJsonUtils::get_value(root, uint64_t(0)))
             || model->json_type() != ObJsonNodeType::J_STRING
             || OB_ISNULL(input = ObAIFuncJsonUtils::get_value(root, uint64_t(1)))) {
    ret = OB_INVALID_DATA;
  } else if (root->element_count() == 3
             && (OB_ISNULL(dimension = ObAIFuncJsonUtils::get_value(root, uint64_t(2)))
                 || (dimension->json_type() != ObJsonNodeType::J_INT
                     && dimension->json_type() != ObJsonNodeType::J_UINT)
                 || (dimension->json_type() == ObJsonNodeType::J_INT
                         ? dimension->get_int() <= 0
                         : dimension->get_uint() == 0 || dimension->get_uint() > INT64_MAX))) {
    ret = OB_INVALID_DATA;
  } else if (input->json_type() == ObJsonNodeType::J_STRING
             && input->get_data_length() == 0) {
    // JSON_ARRAY cannot distinguish SQL text from a JSON string here.
    ret = OB_NOT_SUPPORTED;
  } else if (OB_FAIL(task.input_.assign_json(*input))) {
  } else {
    task.model_name_ = ObAIFuncJsonUtils::string_value(model);
    if (OB_NOT_NULL(dimension)) {
      task.dimension_ = dimension->json_type() == ObJsonNodeType::J_INT
          ? dimension->get_int() : static_cast<int64_t>(dimension->get_uint());
    }
  }
  return ret;
}

int restore_ai_expression_session(observer::ObInnerSQLConnection &conn,
                                  const schema::ObAIColumnSchema &definition)
{
  conn.get_session().set_sql_mode(definition.get_sql_mode());
  return definition.get_time_zone().empty() ? OB_SUCCESS
      : conn.set_session_variable(ObString::make_string("time_zone"), definition.get_time_zone());
}

int evaluate_ai_task(observer::ObInnerSQLConnection &conn,
                     ObIAllocator &allocator,
                     const schema::ObDatabaseSchema &database_schema,
                     const schema::ObTableSchema &base_schema,
                     const ObString &rowkey_predicate,
                     const ObString &request_hex,
                     int64_t &total_input_bytes,
                     int64_t &total_result_hex_bytes,
                     ObAIWorkerTaskResult &task,
                     bool &stale,
                     const bool prepare_embedding = true)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  stale = false;
  if (OB_ISNULL(task.schema_)) {
    ret = OB_INVALID_ARGUMENT;
  }
  const schema::ObColumnSchemaV2 *request_column = OB_SUCC(ret)
      ? base_schema.get_column_schema(task.schema_->get_request_column_id())
      : NULL;
  const schema::ObColumnSchemaV2 *spec_column = OB_SUCC(ret)
      ? base_schema.get_column_schema(task.schema_->get_result_spec_column_id())
      : NULL;
  const schema::ObColumnSchemaV2 *state_column = OB_SUCC(ret)
      ? base_schema.get_column_schema(task.schema_->get_state_column_id())
      : NULL;
  const ObString arguments = OB_SUCC(ret) && prepare_embedding
      ? embedding_arguments(task.schema_->get_normalized_expr()) : ObString();
  if (OB_SUCC(ret) && (OB_ISNULL(request_column)
                       || OB_ISNULL(spec_column)
                       || OB_ISNULL(state_column)
                       || task.schema_->get_normalized_expr().empty())) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("AI column evaluation metadata is incomplete", K(ret),
             KPC(task.schema_), KP(request_column), KP(spec_column),
             KP(state_column));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(
                    arguments.empty() ? "SELECT HEX((%.*s)) AS __ai_result FROM "
                                      : "SELECT CAST(JSON_ARRAY%.*s AS CHAR CHARACTER SET utf8mb4)"
                                        " AS __ai_result FROM ",
                    arguments.empty() ? task.schema_->get_normalized_expr().length() : arguments.length(),
                    arguments.empty() ? task.schema_->get_normalized_expr().ptr() : arguments.ptr()))) {
    LOG_WARN("failed to append AI expression", K(ret), KPC(task.schema_));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_qualified_table(
                    sql, database_schema.get_database_name_str(),
                    base_schema.get_table_name_str()))) {
    LOG_WARN("failed to append AI base table", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(" WHERE %.*s AND ",
                                      rowkey_predicate.length(),
                                      rowkey_predicate.ptr()))) {
    LOG_WARN("failed to append AI evaluation rowkey", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_identifier(
                    sql, request_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI request guard", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(" = X'%.*s' AND ",
                                      request_hex.length(),
                                      request_hex.ptr()))) {
    LOG_WARN("failed to append AI request value", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_identifier(
                    sql, spec_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI spec guard", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(" = %ld AND ",
                                      task.schema_->get_spec_version()))) {
    LOG_WARN("failed to append AI spec value", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(append_ai_identifier(
                    sql, state_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI state guard", K(ret));
  } else if (OB_SUCC(ret)
             && OB_FAIL(sql.append_fmt(
                    " = %d LIMIT 1",
                    static_cast<int>(schema::AI_COLUMN_VALUE_STATE_PENDING)))) {
    LOG_WARN("failed to finish AI evaluation SQL", K(ret));
  }

  if (OB_SUCC(ret)) {
    ObISQLClient::ReadResult read_result;
    sqlclient::ObMySQLResult *result = NULL;
    sql::ObSQLSessionInfo &session = conn.get_session();
    session.set_table_name_hidden(false);
    if (OB_FAIL(restore_ai_expression_session(conn, *task.schema_))) {
      LOG_WARN("failed to restore AI expression session", K(ret));
    } else if (OB_FAIL(conn.execute_read(sql.string(), read_result))) {
      LOG_WARN("failed to evaluate AI column task", K(ret),
               K(task.schema_->get_table_id()),
               K(task.schema_->get_column_id()));
    } else if (OB_ISNULL(result = read_result.get_result())) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI evaluation result is null", K(ret));
    } else if (OB_FAIL(result->next())) {
      if (OB_ITER_END == ret) {
        ret = OB_SUCCESS;
        stale = true;
      } else {
        LOG_WARN("failed to read AI evaluation result", K(ret));
      }
    } else {
      ObString result_hex;
      ret = result->get_varchar("__ai_result", result_hex);
      if (ret == OB_ERR_NULL_VALUE && arguments.empty()) {
        // HEX(SQL NULL) is SQL NULL, distinct from the hex of an empty string.
        ret = OB_SUCCESS;
      } else if (OB_FAIL(ret)) {
        LOG_WARN("failed to read AI result", K(ret));
      } else if (!arguments.empty()) {
        const int64_t input_bytes = result_hex.length();
        if (input_bytes > AI_WORKER_MAX_INPUT_BYTES
            || input_bytes > AI_WORKER_MAX_BATCH_INPUT_BYTES - total_input_bytes) {
          ret = OB_SIZE_OVERFLOW;
        } else {
          total_input_bytes += input_bytes;
          ret = read_embedding_arguments(allocator, result_hex, task);
        }
      } else if (!is_ai_hex_value(result_hex)) {
        ret = OB_ERR_UNEXPECTED;
        LOG_WARN("AI result is not valid hex", K(ret), K(result_hex.length()));
      } else if (result_hex.length() > AI_WORKER_MAX_RESULT_HEX_BYTES
                 || total_result_hex_bytes
                        > AI_WORKER_MAX_RESULT_HEX_BYTES
                              - result_hex.length()) {
        ret = OB_SIZE_OVERFLOW;
        LOG_WARN("AI row result exceeds bounded worker memory", K(ret),
                 K(result_hex.length()), K(total_result_hex_bytes),
                 K(AI_WORKER_MAX_RESULT_HEX_BYTES));
      } else if (OB_FAIL(ob_write_string(
                     allocator, result_hex, task.result_hex_))) {
        LOG_WARN("failed to copy AI result", K(ret), K(result_hex.length()));
      } else {
        task.result_is_null_ = false;
        total_result_hex_bytes += result_hex.length();
      }
    }
  }
  if ((ret == OB_SIZE_OVERFLOW || ret == OB_NOT_SUPPORTED) && !arguments.empty()) {
    // Release the SQL cursor before evaluating a large input individually.
    ret = evaluate_ai_task(conn, allocator, database_schema, base_schema,
                           rowkey_predicate, request_hex, total_input_bytes, total_result_hex_bytes,
                           task, stale, false);
  }
  return ret;
}

int change_ai_task_group_state(observer::ObInnerSQLConnection &conn,
                               const uint64_t table_id,
                               const ObString &request_hex,
                               const char *lease_hex,
                               const int error_code,
                               const int64_t retry_count,
                               const bool remove_tasks)
{
  int ret = OB_SUCCESS;
  int work_ret = OB_SUCCESS;
  int64_t affected_rows = 0;
  ObSqlString sql;
  if (remove_tasks) {
    if (OB_FAIL(sql.append("DELETE FROM "))) {
      LOG_WARN("failed to start stale AI task delete", K(ret));
    } else if (OB_FAIL(append_ai_task_table(sql))) {
      LOG_WARN("failed to append centralized stale AI task table", K(ret));
    } else if (OB_FAIL(sql.append(" WHERE "))) {
      LOG_WARN("failed to append stale AI task WHERE", K(ret));
    } else if (OB_FAIL(append_ai_task_group_predicate(
                   sql, table_id, request_hex))) {
      LOG_WARN("failed to append stale AI task key", K(ret));
    } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'",
                                     AI_TASK_LEASE_TOKEN, lease_hex))) {
      LOG_WARN("failed to append stale AI task lease", K(ret));
    }
  } else {
    const int64_t shift = std::min<int64_t>(retry_count, 6);
    const int64_t delay_seconds = std::min<int64_t>(1LL << shift, 60);
    if (OB_FAIL(sql.append("UPDATE "))) {
      LOG_WARN("failed to start AI task retry", K(ret));
    } else if (OB_FAIL(append_ai_task_table(sql))) {
      LOG_WARN("failed to append centralized AI retry task table", K(ret));
    } else if (OB_FAIL(sql.append_fmt(
                   " SET `%s` = %d, `%s` = `%s` + 1,"
                   " `%s` = DATE_ADD(NOW(6), INTERVAL %ld SECOND),"
                   " `%s` = NULL, `%s` = %d,"
                   " `%s` = 'AI expression evaluation failed',"
                   " `%s` = NOW(6) WHERE ",
                   AI_TASK_STATE,
                   static_cast<int>(schema::AI_COLUMN_TASK_STATE_RETRY),
                   AI_TASK_RETRY_COUNT, AI_TASK_RETRY_COUNT,
                   AI_TASK_ELIGIBLE_TS, delay_seconds,
                   AI_TASK_LEASE_TOKEN, AI_TASK_LAST_ERROR_CODE, error_code,
                   AI_TASK_LAST_ERROR_MESSAGE, AI_TASK_GMT_MODIFIED))) {
      LOG_WARN("failed to append AI task retry values", K(ret));
    } else if (OB_FAIL(append_ai_task_group_predicate(
                   sql, table_id, request_hex))) {
      LOG_WARN("failed to append AI retry task key", K(ret));
    } else if (OB_FAIL(sql.append_fmt(" AND `%s` = X'%s'",
                                     AI_TASK_LEASE_TOKEN, lease_hex))) {
      LOG_WARN("failed to append AI retry task lease", K(ret));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI task state transaction", K(ret),
             K(remove_tasks));
  } else if (OB_SUCC(ret)) {
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(conn.execute_write(sql.string(), affected_rows))) {
      LOG_WARN("failed to change AI task group state", K(ret), K(sql),
               K(remove_tasks));
    }
    work_ret = ret;
    ret = finish_ai_worker_transaction(conn, work_ret);
  }
  return ret;
}

int append_ai_writeback_guard(ObSqlString &sql, const schema::ObTableSchema &base_schema,
                              const schema::ObAIColumnSchema &ai_schema, const ObString &request_hex)
{
  int ret = OB_SUCCESS;
  const auto *request_column = base_schema.get_column_schema(ai_schema.get_request_column_id());
  const auto *spec_column = base_schema.get_column_schema(ai_schema.get_result_spec_column_id());
  const auto *state_column = base_schema.get_column_schema(ai_schema.get_state_column_id());
  if (OB_ISNULL(request_column) || OB_ISNULL(spec_column)
      || OB_ISNULL(state_column)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("AI writeback guard metadata is missing", K(ret), K(ai_schema.get_column_id()));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, request_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback request guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = X'%.*s' AND ", request_hex.length(),
                 request_hex.ptr()))) {
    LOG_WARN("failed to append AI writeback request id", K(ret));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, spec_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback spec guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = %ld AND ", ai_schema.get_spec_version()))) {
    LOG_WARN("failed to append AI writeback spec version", K(ret));
  } else if (OB_FAIL(append_ai_identifier(
                 sql, state_column->get_column_name_str()))) {
    LOG_WARN("failed to append AI writeback state guard", K(ret));
  } else if (OB_FAIL(sql.append_fmt(
                 " = %d",
                 static_cast<int>(schema::AI_COLUMN_VALUE_STATE_PENDING)))) {
    LOG_WARN("failed to append AI writeback pending state", K(ret));
  }
  return ret;
}

// Lock the base row and select only derivations that still belong to this
// request. This keeps a single UPDATE for triggers, constraints and indexes.
int select_current_ai_tasks(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            ObIArray<const ObAIWorkerTaskResult *> &current)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  OZ(sql.append("SELECT "));
  for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
    OZ(sql.append(i > 0 ? ", IFNULL(" : "IFNULL("));
    OZ(append_ai_writeback_guard(sql, base_schema, *current.at(i)->schema_, request_hex));
    OZ(sql.append(", 0)"));
  }
  if (OB_FAIL(ret)) {
  } else if (OB_FAIL(sql.append(" FROM "))) {
  } else if (OB_FAIL(append_ai_qualified_table(sql, database_schema.get_database_name_str(),
                                               base_schema.get_table_name_str()))) {
  } else if (OB_FAIL(sql.append_fmt(" WHERE %.*s FOR UPDATE", rowkey_predicate.length(), rowkey_predicate.ptr()))) {
  } else {
    ObISQLClient::ReadResult rows;
    sqlclient::ObMySQLResult *result = nullptr;
    if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(result->next())) {
      if (OB_ITER_END == ret) {
        current.reset();
        ret = OB_SUCCESS;
      }
    } else {
      int64_t kept = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < current.count(); ++i) {
        int64_t matches = 0;
        if (OB_FAIL(result->get_int(i, matches))) {
        } else if (matches != 0) {
          current.at(kept++) = current.at(i);
        }
      }
      while (current.count() > kept) {
        current.pop_back();
      }
    }
  }
  return ret;
}

// Publish one group of AI values with a single UPDATE. When with_guard is set
// the pending guards of the whole group are folded into the WHERE clause, so
// this UPDATE both locks the base row and verifies that every request still
// belongs to this worker; published then tells the caller whether the whole
// group was still current. Without the guard the caller has already locked and
// filtered the base row, and only exactly one affected row is acceptable.
int update_ai_results(observer::ObInnerSQLConnection &conn,
                      const schema::ObDatabaseSchema &database_schema,
                      const schema::ObTableSchema &base_schema,
                      const ObString &rowkey_predicate,
                      const ObString &request_hex,
                      const ObIArray<const ObAIWorkerTaskResult *> &tasks,
                      const bool with_guard, bool &published)
{
  int ret = OB_SUCCESS;
  int64_t base_affected_rows = 0;
  ObSqlString update_sql;
  published = false;
  if (tasks.empty()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(update_sql.append("UPDATE "))) {
    LOG_WARN("failed to start AI writeback SQL", K(ret));
  } else if (OB_FAIL(append_ai_qualified_table(
                 update_sql, database_schema.get_database_name_str(),
                 base_schema.get_table_name_str()))) {
    LOG_WARN("failed to append AI writeback base table", K(ret));
  } else if (OB_FAIL(update_sql.append(" SET "))) {
    LOG_WARN("failed to append AI writeback SET", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = *tasks.at(i);
    const schema::ObColumnSchemaV2 *result_column = OB_ISNULL(task.schema_)
        ? NULL : base_schema.get_column_schema(task.schema_->get_column_id());
    const schema::ObColumnSchemaV2 *state_column = OB_ISNULL(task.schema_)
        ? NULL : base_schema.get_column_schema(task.schema_->get_state_column_id());
    if (OB_ISNULL(result_column) || OB_ISNULL(state_column)) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI writeback column metadata is missing", K(ret), K(i));
    } else if (i > 0 && OB_FAIL(update_sql.append(", "))) {
      LOG_WARN("failed to append AI writeback delimiter", K(ret));
    } else if (OB_FAIL(append_ai_identifier(
                   update_sql, result_column->get_column_name_str()))) {
      LOG_WARN("failed to append AI result column", K(ret));
    } else if (OB_FAIL(task.result_is_null_ || OB_SUCCESS != task.eval_ret_
                           ? update_sql.append(" = NULL, ")
                           : update_sql.append_fmt(" = CONVERT(X'%.*s' USING utf8mb4), ",
                                                   task.result_hex_.length(),
                                                   task.result_hex_.empty() ? "" : task.result_hex_.ptr()))) {
      LOG_WARN("failed to append AI result value", K(ret));
    } else if (OB_FAIL(append_ai_identifier(
                   update_sql, state_column->get_column_name_str()))) {
      LOG_WARN("failed to append AI value state column", K(ret));
    } else {
      const schema::ObAIColumnValueState value_state =
          OB_SUCCESS == task.eval_ret_ ? schema::AI_COLUMN_VALUE_STATE_READY
                                       : schema::AI_COLUMN_VALUE_STATE_FAILED;
      if (OB_FAIL(update_sql.append_fmt(
              " = %d", static_cast<int>(value_state)))) {
        LOG_WARN("failed to append AI value state", K(ret));
      }
    }
  }
  if (OB_SUCC(ret)
      && OB_FAIL(update_sql.append_fmt(" WHERE %.*s",
                                      rowkey_predicate.length(),
                                      rowkey_predicate.ptr()))) {
    LOG_WARN("failed to append AI writeback rowkey", K(ret));
  }
  for (int64_t i = 0; OB_SUCC(ret) && with_guard && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = *tasks.at(i);
    if (OB_ISNULL(task.schema_)) {
      ret = OB_ERR_UNEXPECTED;
      LOG_WARN("AI writeback guard metadata is missing", K(ret), K(i));
    } else if (OB_FAIL(update_sql.append(" AND "))) {
      LOG_WARN("failed to append AI writeback guard delimiter", K(ret));
    } else if (OB_FAIL(append_ai_writeback_guard(
                   update_sql, base_schema, *task.schema_, request_hex))) {
      LOG_WARN("failed to append AI writeback guard", K(ret));
    }
  }
  if (OB_SUCC(ret) && OB_FAIL(conn.execute_write(update_sql.string(), base_affected_rows))) {
    LOG_WARN("failed to publish AI results", K(ret), K(update_sql));
  } else if (OB_SUCC(ret) && !with_guard && base_affected_rows != 1) {
    ret = OB_EAGAIN;
  } else if (OB_SUCC(ret) && with_guard && base_affected_rows > 1) {
    // The rowkey predicate identifies exactly one base row.
    ret = OB_EAGAIN;
  } else if (OB_SUCC(ret)) {
    published = base_affected_rows == 1;
  }
  return ret;
}

// Lock the persisted definition in the writeback transaction. A concurrent
// redefinition updates this same row, so its commit orders publication.
template <typename TaskArray>
int lock_ai_definitions(observer::ObInnerSQLConnection &conn,
                        const uint64_t table_id,
                        const TaskArray &tasks,
                        ObIArray<const ObAIWorkerTaskResult *> &current)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  int64_t count = 0;
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &task = tasks.at(i);
    if (!task.stale_) {
      if (count == 0) {
        OZ(sql.assign_fmt("SELECT column_id, spec_version FROM oceanbase.%s"
                          " WHERE table_id = %lu AND column_id IN (",
                          OB_ALL_AI_COLUMN_TNAME, schema::ObSchemaUtils::get_extract_schema_id(table_id)));
      }
      OZ(sql.append_fmt("%s%lu", count == 0 ? "" : ", ", task.column_id_));
      ++count;
    }
  }
  if (OB_SUCC(ret) && count > 0) {
    ObISQLClient::ReadResult rows;
    sqlclient::ObMySQLResult *result = nullptr;
    if (OB_FAIL(sql.append(") ORDER BY column_id FOR UPDATE"))) {
    } else if (OB_FAIL(conn.execute_read(sql.string(), rows))) {
    } else if (OB_ISNULL(result = rows.get_result())) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      while (OB_SUCC(ret) && OB_SUCC(ret = result->next())) {
        int64_t column_id = 0;
        int64_t version = 0;
        OZ(result->get_int(int64_t{0}, column_id));
        OZ(result->get_int(1, version));
        for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
          const ObAIWorkerTaskResult &task = tasks.at(i);
          if (!task.stale_ && task.column_id_ == static_cast<uint64_t>(column_id)
              && task.schema_->get_spec_version() == version) {
            ret = current.push_back(&task);
            break;
          }
        }
      }
      if (ret == OB_ITER_END) {
        ret = OB_SUCCESS;
      }
    }
  }
  return ret;
}

int delete_ai_task_subset(observer::ObInnerSQLConnection &conn,
                          const uint64_t table_id, const ObString &request_hex,
                          const char *lease_hex, const ObIArray<uint64_t> &columns,
                          const bool require_all)
{
  int ret = OB_SUCCESS;
  if (!columns.empty()) {
    ObSqlString cleanup;
    int64_t deleted = 0;
    OZ(cleanup.append("DELETE FROM "));
    OZ(append_ai_task_table(cleanup));
    OZ(cleanup.append(" WHERE "));
    OZ(append_ai_task_group_predicate(cleanup, table_id, request_hex));
    OZ(cleanup.append_fmt(" AND lease_token = X'%s' AND column_id IN (", lease_hex));
    for (int64_t i = 0; OB_SUCC(ret) && i < columns.count(); ++i) {
      OZ(cleanup.append_fmt("%s%lu", i == 0 ? "" : ", ", columns.at(i)));
    }
    OZ(cleanup.append(")"));
    OZ(conn.execute_write(cleanup.string(), deleted));
    if (OB_SUCC(ret) && require_all && deleted != columns.count()) {
      ret = OB_EAGAIN;
    }
  }
  return ret;
}

template <typename TaskArray>
int writeback_ai_task_group(observer::ObInnerSQLConnection &conn,
                            const schema::ObDatabaseSchema &database_schema,
                            const schema::ObTableSchema &base_schema,
                            const uint64_t table_id,
                            const ObString &rowkey_predicate,
                            const ObString &request_hex,
                            const char *lease_hex,
                            const TaskArray &tasks)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(conn.start_transaction())) {
    LOG_WARN("failed to start AI writeback transaction", K(ret));
  } else {
    ObSEArray<const ObAIWorkerTaskResult *, 4> current;
    conn.get_session().set_table_name_hidden(false);
    if (OB_FAIL(lock_ai_definitions(conn, table_id, tasks, current))) {
      LOG_WARN("failed to lock AI definitions", K(ret), K(table_id));
    }
    // Every definition is still current, so publish the whole group with one
    // guarded UPDATE: its WHERE clause carries the pending guards of all tasks,
    // which both takes the base row lock and proves that each request still
    // belongs to this worker. This replaces the separate locked guard SELECT
    // plus the unguarded UPDATE in the common case.
    bool published_group = false;
    if (OB_SUCC(ret) && !current.empty() && current.count() == tasks.count()) {
      if (OB_FAIL(update_ai_results(conn, database_schema, base_schema, rowkey_predicate,
                                    request_hex, current, true /*with_guard*/, published_group))) {
        LOG_WARN("failed to publish guarded AI results", K(ret), K(table_id));
      }
    }
    // At least one pending guard no longer matches (concurrent update, newer
    // request or definition change): re-read the guards under the row lock and
    // publish only the values that survived.
    if (OB_SUCC(ret) && !current.empty() && !published_group) {
      bool fallback_published = false;
      if (OB_FAIL(select_current_ai_tasks(conn, database_schema, base_schema, rowkey_predicate,
                                          request_hex, current))) {
        LOG_WARN("failed to verify AI request on the base row", K(ret), K(table_id));
      } else if (!current.empty()
                 && OB_FAIL(update_ai_results(conn, database_schema, base_schema, rowkey_predicate,
                                              request_hex, current, false /*with_guard*/,
                                              fallback_published))) {
      }
    }
    ObSEArray<uint64_t, 4> published_columns;
    ObSEArray<uint64_t, 4> stale_columns;
    if (published_group) {
      for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
        OZ(published_columns.push_back(tasks.at(i).column_id_));
      }
    } else {
      int64_t published_idx = 0;
      for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
        const ObAIWorkerTaskResult &task = tasks.at(i);
        if (published_idx < current.count() && current.at(published_idx) == &task) {
          OZ(published_columns.push_back(task.column_id_));
          ++published_idx;
        } else {
          OZ(stale_columns.push_back(task.column_id_));
        }
      }
    }
    OZ(delete_ai_task_subset(conn, table_id, request_hex, lease_hex, published_columns, true));
    OZ(delete_ai_task_subset(conn, table_id, request_hex, lease_hex, stale_columns, false));
    ret = finish_ai_worker_transaction(conn, ret);
  }
  return ret;
}

template <typename TaskArray>
int finalize_ai_task_group(observer::ObInnerSQLConnection &conn,
                           const AIWorkerTaskGroup &group,
                           const char *lease_hex,
                           TaskArray &tasks)
{
  int ret = OB_SUCCESS;
  bool need_retry = false;
  int first_error = OB_SUCCESS;
  int64_t max_retry_count = 0;
  for (int64_t i = 0; i < tasks.count(); ++i) {
    max_retry_count = std::max(max_retry_count, tasks.at(i).retry_count_);
    if (OB_SUCCESS != tasks.at(i).eval_ret_) {
      if (OB_SUCCESS == first_error) {
        first_error = tasks.at(i).eval_ret_;
      }
      if (tasks.at(i).retry_count_
          < tasks.at(i).schema_->get_max_retries()) {
        need_retry = true;
      }
    }
  }
  if (need_retry) {
    if (OB_FAIL(change_ai_task_group_state(
            conn, group.table_id_, group.request_hex_, lease_hex,
            first_error, max_retry_count, false))) {
      LOG_WARN("failed to reschedule AI task group", K(ret));
    }
  } else {
    const int writeback_ret = writeback_ai_task_group(
        conn, *group.database_schema_, *group.base_schema_, group.table_id_,
        group.rowkey_predicate_, group.request_hex_, lease_hex, tasks);
    if (OB_SUCCESS == writeback_ret) {
      // Complete: all affected AI values became visible in one transaction.
    } else if (OB_EAGAIN == writeback_ret) {
      LOG_INFO("AI task group lease changed during writeback",
               K(writeback_ret), "table_id", group.table_id_);
    } else {
      bool retry_writeback = false;
      for (int64_t i = 0; i < tasks.count(); ++i) {
        retry_writeback = retry_writeback || (!tasks.at(i).stale_
            && tasks.at(i).retry_count_ < tasks.at(i).schema_->get_max_retries());
      }
      if (retry_writeback) {
        if (OB_FAIL(change_ai_task_group_state(
                conn, group.table_id_, group.request_hex_, lease_hex,
                writeback_ret, max_retry_count, false))) {
          LOG_WARN("failed to reschedule AI writeback", K(ret),
                   K(writeback_ret));
        }
      } else {
        for (int64_t i = 0; i < tasks.count(); ++i) {
          tasks.at(i).eval_ret_ = writeback_ret;
          tasks.at(i).result_hex_.reset();
        }
        if (OB_FAIL(writeback_ai_task_group(
                conn, *group.database_schema_, *group.base_schema_, group.table_id_,
                group.rowkey_predicate_, group.request_hex_,
                lease_hex, tasks))) {
          LOG_WARN("failed to persist terminal AI writeback failure",
                   K(ret), K(writeback_ret));
        }
      }
    }
  }
  return ret;
}

int store_embedding_result(ObIAllocator &allocator, const ObString &result,
                           int64_t &total_bytes, ObAIWorkerTaskResult &task)
{
  int ret = OB_SUCCESS;
  const int64_t size = 2L * result.length();
  char *buffer = nullptr;
  if (size > AI_WORKER_MAX_RESULT_HEX_BYTES - total_bytes) {
    ret = OB_SIZE_OVERFLOW;
  } else if (OB_ISNULL(buffer = static_cast<char *>(allocator.alloc(size)))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else {
    static const char HEX[] = "0123456789ABCDEF";
    for (int64_t i = 0; i < result.length(); ++i) {
      const auto value = static_cast<unsigned char>(result.ptr()[i]);
      buffer[2 * i] = HEX[value >> 4];
      buffer[2 * i + 1] = HEX[value & 0xF];
    }
    task.result_hex_.assign_ptr(buffer, size);
    task.result_is_null_ = false;
    total_bytes += size;
  }
  return ret;
}

int evaluate_embedding_batches(ObIAllocator &allocator,
                               ObIArray<ObAIWorkerTaskResult> &tasks,
                               int64_t &total_result_bytes)
{
  int ret = OB_SUCCESS;
  for (int64_t i = 0; OB_SUCC(ret) && i < tasks.count(); ++i) {
    const ObAIWorkerTaskResult &seed = tasks.at(i);
    if (seed.evaluated_ || seed.stale_ || seed.eval_ret_ != OB_SUCCESS || seed.input_.is_null()) {
      continue;
    }
    ObArray<int64_t> indices;
    ObArray<AIEmbeddingInput> inputs;
    for (int64_t j = i; OB_SUCC(ret) && j < tasks.count(); ++j) {
      ObAIWorkerTaskResult &task = tasks.at(j);
      if (!task.evaluated_ && !task.stale_ && task.eval_ret_ == OB_SUCCESS
          && !task.input_.is_null() && task.model_name_ == seed.model_name_
          && task.dimension_ == seed.dimension_) {
        OZ(indices.push_back(j));
        OZ(inputs.push_back(task.input_));
        task.evaluated_ = true;
      }
    }
    if (OB_SUCC(ret)) {
      ObArenaAllocator result_allocator("AIEmbedResults");
      ObArray<ObString> results;
      bool input_error = false;
      int eval_ret = embed_ai_inputs(result_allocator, seed.model_name_, seed.dimension_,
                                    inputs, results, &input_error);
      if (eval_ret == OB_SUCCESS && results.count() != indices.count()) {
        eval_ret = OB_INVALID_DATA;
        input_error = true;
      }
      for (int64_t j = 0; j < indices.count(); ++j) {
        ObAIWorkerTaskResult &task = tasks.at(indices.at(j));
        task.eval_ret_ = eval_ret;
        if (eval_ret == OB_SUCCESS) {
          task.eval_ret_ = store_embedding_result(
              allocator, results.at(j), total_result_bytes, task);
        } else if (input_error && indices.count() > 1) {
          // A provider can reject the whole request for one invalid input.
          // Identify those inputs without using the other rows' retry budgets.
          ObArenaAllocator single_allocator("AIEmbedSingle");
          ObArray<AIEmbeddingInput> single_input;
          ObArray<ObString> single_result;
          int single_ret = single_input.push_back(task.input_);
          if (single_ret == OB_SUCCESS) {
            single_ret = embed_ai_inputs(single_allocator, task.model_name_, task.dimension_,
                                         single_input, single_result);
          }
          if (single_ret == OB_SUCCESS && single_result.count() == 1) {
            single_ret = store_embedding_result(
                allocator, single_result.at(0), total_result_bytes, task);
          } else if (single_ret == OB_SUCCESS) {
            single_ret = OB_INVALID_DATA;
          }
          task.eval_ret_ = single_ret;
        }
      }
    }
  }
  return ret;
}

int load_ai_task_group_schema(schema::ObSchemaGetterGuard &schema_guard,
                              AIWorkerTaskGroup &group)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(schema_guard.get_table_schema(group.table_id_, group.base_schema_))) {
  } else if (OB_ISNULL(group.base_schema_) || !group.base_schema_->is_user_table()
             || group.base_schema_->is_index_table()
             || group.base_schema_->get_ai_column_schema_count() <= 0) {
    group.stale_ = true;
  } else if (OB_FAIL(schema_guard.get_database_schema(
                 group.base_schema_->get_database_id(), group.database_schema_))) {
    group.database_schema_ = nullptr;
  } else if (OB_ISNULL(group.database_schema_)) {
    group.stale_ = true;
  }
  return ret;
}

int process_ai_task_batch(std::mutex &claim_mutex, bool &did_work, int64_t &next_wait_us,
                          share::IAIColumnTaskNotifier &notifier)
{
  int ret = OB_SUCCESS;
  ObArenaAllocator allocator("AIColumnWorker");
  common::sqlclient::ObISQLConnectionGuard conn_guard;
  observer::ObInnerSQLConnection *conn = nullptr;
  schema::ObSchemaGetterGuard schema_guard;
  ObSEArray<AIWorkerTaskGroup, 16> groups;
  ObSEArray<ObAIWorkerTaskResult, 32> tasks;
  char lease_hex[33] = {};
  did_work = false;
  next_wait_us = AI_WORKER_RECOVERY_SCAN_US;
  if (OB_FAIL(observer::ObInnerSQLConnection::
          create_connection_with_owned_session(false, 0, conn_guard))) {
    LOG_WARN("failed to create AI worker SQL connection", K(ret));
  } else if (OB_ISNULL(conn = static_cast<observer::ObInnerSQLConnection *>(conn_guard.get_ptr()))) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    conn->get_session().set_ai_column_internal_dml(true);
    conn->set_user_timeout(AI_WORKER_METADATA_QUERY_TIMEOUT_US);
    // Only selection and claiming are serialized within this process. Inference
    // and writeback can run in parallel, and the SQL lease guards other processes.
    std::lock_guard<std::mutex> guard(claim_mutex);
    if (OB_FAIL(find_ai_task_candidates(*conn, allocator, groups, next_wait_us))) {
    } else if (!groups.empty()) {
      OZ(generate_ai_lease_id(lease_hex));
      OZ(claim_ai_task_groups(*conn, groups, lease_hex, did_work));
      if (OB_SUCC(ret) && !did_work) {
        next_wait_us = 1000;
      }
    }
    conn->set_user_timeout(0);
  }

  if (OB_SUCC(ret) && did_work) {
    // The claim transaction above has committed and claim_mutex_ is released.
    // Let one more worker claim the next batch while this worker spends time in
    // the model calls. wakeup() must not be called while holding worker_cond_.
    notifier.wakeup();
  }

  if (OB_SUCC(ret) && did_work) {
    OZ(GCTX.schema_service_->get_runtime_schema_guard_with_version_in_inner_table(schema_guard));
    for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
      const int schema_ret = load_ai_task_group_schema(schema_guard, groups.at(i));
      if (schema_ret != OB_SUCCESS) {
        LOG_WARN("failed to load AI task schema", K(schema_ret), "table_id", groups.at(i).table_id_);
      }
    }
    OZ(fetch_claimed_ai_tasks(*conn, allocator, lease_hex, groups, tasks));
    if (OB_FAIL(ret)) {
      const int release_ret = release_ai_task_groups(*conn, groups, lease_hex);
      if (release_ret != OB_SUCCESS) {
        LOG_WARN("failed to release unreadable AI task batch", K(ret), K(release_ret));
      }
    }
    int64_t total_input_bytes = 0;
    int64_t total_result_bytes = 0;
    for (int64_t i = 0; OB_SUCC(ret) && i < groups.count(); ++i) {
      AIWorkerTaskGroup &group = groups.at(i);
      int group_ret = OB_SUCCESS;
      if (group.stale_) {
        group_ret = change_ai_task_group_state(*conn, group.table_id_, group.request_hex_,
                                               lease_hex, OB_SCHEMA_ERROR, 0, true);
      } else if (group.task_begin_ < group.task_end_) {
        group_ret = conn->get_session().set_default_database(
            group.database_schema_->get_database_name_str());
        for (int64_t j = group.task_begin_; j < group.task_end_; ++j) {
          ObAIWorkerTaskResult &task = tasks.at(j);
          if (!task.stale_) {
            task.eval_ret_ = group_ret == OB_SUCCESS
                ? evaluate_ai_task(*conn, allocator, *group.database_schema_, *group.base_schema_,
                                   group.rowkey_predicate_, group.request_hex_, total_input_bytes,
                                   total_result_bytes, task, task.stale_)
                : group_ret;
          }
        }
      }
      if (group_ret != OB_SUCCESS) {
        LOG_WARN("failed to prepare AI task group", K(group_ret), "table_id", group.table_id_);
      }
    }
    if (OB_SUCC(ret)) {
      const int batch_ret = evaluate_embedding_batches(allocator, tasks, total_result_bytes);
      if (batch_ret != OB_SUCCESS) {
        LOG_WARN("failed to build embedding batches", K(batch_ret));
        for (int64_t i = 0; i < tasks.count(); ++i) {
          ObAIWorkerTaskResult &task = tasks.at(i);
          if (task.eval_ret_ == OB_SUCCESS && task.result_is_null_ && !task.input_.is_null()) {
            task.eval_ret_ = batch_ret;
          }
        }
      }
      for (int64_t i = 0; i < groups.count(); ++i) {
        const AIWorkerTaskGroup &group = groups.at(i);
        if (!group.stale_ && group.task_begin_ < group.task_end_) {
          ObArrayWrap<ObAIWorkerTaskResult> group_tasks(&tasks.at(group.task_begin_),
                                                       group.task_end_ - group.task_begin_);
          int group_ret = conn->get_session().set_default_database(
              group.database_schema_->get_database_name_str());
          for (int64_t j = group_tasks.count() - 1; group_ret == OB_SUCCESS && j >= 0; --j) {
            if (!group_tasks.at(j).stale_) {
              group_ret = restore_ai_expression_session(*conn, *group_tasks.at(j).schema_);
              break;
            }
          }
          if (group_ret == OB_SUCCESS) {
            group_ret = finalize_ai_task_group(*conn, group, lease_hex, group_tasks);
          }
          if (group_ret != OB_SUCCESS) {
            LOG_WARN("failed to finalize AI task group", K(group_ret), "table_id", group.table_id_);
          }
        }
      }
    }
  }
  return ret;
}

} // namespace

ObAiService::ObAiService()
  : share::ObThreadPool(),
    is_inited_(false),
    worker_cond_(),
    wakeup_generation_(0)
{
}

ObAiService::~ObAiService()
{
  destroy();
}

int ObAiService::server_module_init(ObAiService* &ai_service)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(ai_service)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(ai_service->init())) {
  }
  return ret;
}

int ObAiService::init()
{
  int ret = OB_SUCCESS;
  const int64_t worker_thread_count = config::ai_column_worker_thread_count();
  if (IS_INIT) {
    ret = OB_INIT_TWICE;
    LOG_WARN("ObAiService already initialized", K(ret));
  } else if (OB_UNLIKELY(worker_thread_count < AI_WORKER_MIN_THREAD_COUNT
                         || worker_thread_count > AI_WORKER_MAX_THREAD_COUNT)) {
    ret = OB_INVALID_CONFIG;
    LOG_WARN("invalid AI column worker thread count",
             K(ret), K(worker_thread_count));
  } else if (FALSE_IT(ObThreadPool::set_run_wrapper(
                 share::server_runtime()))) {
  } else if (OB_FAIL(ObThreadPool::set_thread_count(worker_thread_count))) {
    LOG_WARN("failed to configure AI worker thread count",
             K(ret), K(worker_thread_count));
  } else if (OB_FAIL(worker_cond_.init(ObWaitEventIds::DEFAULT_COND_WAIT))) {
    LOG_WARN("failed to initialize AI worker condition", K(ret));
  } else if (OB_FAIL(ObThreadPool::init())) {
    LOG_WARN("failed to initialize AI worker thread", K(ret));
    worker_cond_.destroy();
  } else {
    is_inited_ = true;
    LOG_INFO("AI service initialized", K(worker_thread_count));
  }
  return ret;
}

int ObAiService::start()
{
  int ret = OB_SUCCESS;
  if (!is_inited_) {
    ret = OB_NOT_INIT;
    LOG_WARN("AI service is not initialized", K(ret));
  } else if (OB_FAIL(ObThreadPool::start())) {
    LOG_WARN("failed to start AI worker", K(ret));
  }
  return ret;
}

void ObAiService::stop()
{
  ObThreadPool::stop();
  // wakeup() only signals one worker, so every worker must be released here.
  // Holding worker_cond_ closes the race with a worker that is about to wait:
  // it re-checks has_set_stop() under the same lock before sleeping.
  ObThreadCondGuard guard(worker_cond_);
  worker_cond_.broadcast();
}

void ObAiService::wait()
{
  ObThreadPool::wait();
}

void ObAiService::destroy()
{
  if (is_inited_) {
    stop();
    wait();
    worker_cond_.destroy();
    is_inited_ = false;
  }
}

void ObAiService::run1()
{
  while (!has_set_stop()) {
    uint64_t generation = 0;
    {
      ObThreadCondGuard guard(worker_cond_);
      generation = wakeup_generation_;
    }
    bool did_work = false;
    int64_t next_wait_us = AI_WORKER_RECOVERY_SCAN_US;
    const int ret = process_one_round_(did_work, next_wait_us);
    if (OB_SUCCESS != ret) {
      LOG_WARN("AI worker round failed", K(ret));
      // A round that claimed a batch has already bumped wakeup_generation_ to
      // wake another worker, which would skip the backoff for this failed
      // round. Re-read the generation so retries stay rate limited.
      uint64_t backoff_generation = 0;
      {
        ObThreadCondGuard guard(worker_cond_);
        backoff_generation = wakeup_generation_;
      }
      wait_for_work_(AI_WORKER_ERROR_BACKOFF_US, backoff_generation);
    } else if (!did_work) {
      wait_for_work_(next_wait_us, generation);
    }
  }
}

void ObAiService::wakeup()
{
  ObThreadCondGuard guard(worker_cond_);
  // One worker is enough: claim_mutex_ serializes claims and a successful claim
  // wakes another worker, so pending batches are still claimed in parallel.
  ++wakeup_generation_;
  worker_cond_.signal();
}

void ObAiService::wait_for_work_(const int64_t wait_us, const uint64_t generation)
{
  ObThreadCondGuard guard(worker_cond_);
  if (wakeup_generation_ == generation && !has_set_stop()) {
    worker_cond_.wait_us(std::max<int64_t>(1, wait_us));
  }
}

int ObAiService::process_one_round_(bool &did_work, int64_t &next_wait_us)
{
  int ret = OB_SUCCESS;
  did_work = false;
  next_wait_us = AI_WORKER_RECOVERY_SCAN_US;
  if (OB_ISNULL(GCTX.schema_service_)) {
    ret = OB_NOT_INIT;
    LOG_WARN("schema service is null for AI worker", K(ret));
  } else if (OB_FAIL(process_ai_task_batch(claim_mutex_, did_work, next_wait_us, *this))) {
    LOG_WARN("failed to process centralized AI task", K(ret));
  }
  return ret;
}

int ObAiService::get_ai_service_guard(ObAiServiceGuard &ai_service_guard)
{
  // TODO: implement after cache support
  int ret = OB_SUCCESS;
  return ret;
}

ObAiServiceGuard::ObAiServiceGuard()
  : local_allocator_(ObMemAttr("AiServiceGuard", ObCtxIds::DEFAULT_CTX_ID))
{
}

ObAiServiceGuard::~ObAiServiceGuard()
{
}

int ObAiServiceGuard::check_access_privilege()
{
  int ret = OB_SUCCESS;
  bool has_priv = false;

  sql::ObSQLSessionInfo *session = nullptr;
  if (OB_ISNULL(session = THIS_WORKER.get_session())) {
    // system background task thread do not have session, skip check
  } else {
    ObArenaAllocator tmp_allocator;
    share::schema::ObSchemaGetterGuard *schema_guard = session->get_cur_exec_ctx()->get_sql_ctx()->schema_guard_;
    if (OB_ISNULL(schema_guard)) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      sql::ObAIServiceEndpointPrivUtil priv_util(*schema_guard);
      share::schema::ObSessionPrivInfo session_priv;
      uint64_t user_id = session->get_priv_user_id();
      if (user_id == OB_INVALID_ID) {
        user_id = OB_SYS_USER_ID;
      }
      if (OB_FAIL(schema_guard->get_session_priv_info(
                                                    user_id,
                                                    session->get_database_name(),
                                                    session_priv))) {
      } else if (OB_FAIL(priv_util.check_access_ai_model_priv(tmp_allocator, session_priv, has_priv))) {
      } else if (!has_priv) {
        ret = OB_ERR_NO_PRIVILEGE;
        LOG_WARN("no privilege for ai model access", K(ret));
        LOG_USER_ERROR(OB_ERR_NO_PRIVILEGE, "access ai model");
      }
    }
  }

  return ret;
}

int ObAiServiceGuard::get_ai_endpoint(const common::ObString &name, const share::ObAiModelEndpointInfo *&endpoint_info)
{
  int ret = OB_SUCCESS;
  ObAiModelEndpointInfo *tmp_endpoint_info = nullptr;

  if (OB_FAIL(check_access_privilege())) {
  } else if (OB_ISNULL(tmp_endpoint_info = OB_NEWx(ObAiModelEndpointInfo, &local_allocator_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(ObAiServiceExecutor::read_ai_endpoint(local_allocator_, name, *tmp_endpoint_info))) {
  } else {
    endpoint_info = tmp_endpoint_info;
  }
  return ret;
}

int ObAiServiceGuard::get_ai_endpoint_by_ai_model_name(const common::ObString &ai_model_name, const share::ObAiModelEndpointInfo *&endpoint_info, bool need_check)
{
  int ret = OB_SUCCESS;
  ObAiModelEndpointInfo *tmp_endpoint_info = nullptr;

  if (need_check && OB_FAIL(check_access_privilege())) {
    LOG_WARN("failed to check access privilege", K(ret));
  } else if (OB_ISNULL(tmp_endpoint_info = OB_NEWx(ObAiModelEndpointInfo, &local_allocator_))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_FAIL(ObAiServiceExecutor::read_ai_endpoint_by_ai_model_name(local_allocator_, ai_model_name, *tmp_endpoint_info))) {
  } else {
    endpoint_info = tmp_endpoint_info;
  }
  return ret;
}

} // namespace omt
} // namespace oceanbase
