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

#ifndef _OBMP_QUERY_H_
#define _OBMP_QUERY_H_

#include "lib/string/ob_string.h"
#include "rpc/obmysql/ob_mysql_packet.h"
#include "share/statement/ob_stmt_type.h"
#include "sql/ob_sql_context.h"
#include "observer/mysql/obmp_base.h"
#include "sql/ob_query_retry_ctrl.h"
#include "observer/mysql/ob_mysql_result_set.h"
namespace oceanbase
{
namespace sql
{
class ObMPParseStat;
}
namespace share
{
namespace schema
{
class ObTableSchema;
}
}
namespace observer
{
class ObMPQuery : public ObMPBase
{
public:
  static const obmysql::ObMySQLCmd COM = obmysql::COM_QUERY;

public:
  explicit ObMPQuery(const share::ObGlobalContext &gctx);
  virtual ~ObMPQuery();

public:
  int64_t get_single_process_timestamp() const { return single_process_timestamp_; }
  int64_t get_exec_start_timestamp() const { return exec_start_timestamp_; }
  int64_t get_exec_end_timestamp() const { return exec_end_timestamp_; }
  int64_t get_send_timestamp() const { return get_receive_timestamp(); }
  void set_is_com_filed_list() { is_com_filed_list_ = true; }
  bool get_is_com_filed_list() const { return is_com_filed_list_; }
protected:
  int process();
  int deserialize();
  int check_readonly_stmt(ObMySQLResultSet &result);
  int is_readonly_stmt(ObMySQLResultSet &result, bool &is_readonly);
  void assign_sql(const char * sql, int64_t sql_length) { sql_.assign_ptr(sql, sql_length); }
private:
  int response_result(ObMySQLResultSet &result, bool force_sync_resp, bool &async_resp_used);
  int get_schema_info_(ObCachedSchemaGuardInfo *cache_info,
                      share::schema::ObSchemaGetterGuard *&schema_guard,
                      int64_t &database_schema_version);
  int do_process(sql::ObSQLSessionInfo &session,
                 bool has_more_result,
                 bool force_sync_resp,
                 bool &async_resp_used,
                 bool &need_disconnect);
  int do_process_trans_ctrl(sql::ObSQLSessionInfo &session,
                            bool has_more_result,
                            bool force_sync_resp,
                            bool &async_resp_used,
                            bool &need_disconnect,
                            stmt::StmtType stmt_type);
  int process_trans_ctrl_cmd(ObSQLSessionInfo &session,
                             bool &need_disconnect,
                             bool &async_resp_used,
                             const bool is_rollback,
                             const bool force_sync_resp,
                             stmt::StmtType stmt_type);
  int process_with_tmp_context(sql::ObSQLSessionInfo &session,
                    bool has_more_result,
                    bool force_sync_resp,
                    bool &async_resp_used,
                    bool &need_disconnect);
  int process_single_stmt(const sql::ObMultiStmtItem &multi_stmt_item,
                          ObSMConnection *conn,
                          sql::ObSQLSessionInfo &session,
                          bool has_more_result,
                          bool force_sync_resp,
                          bool &async_resp_used,
                          bool &need_disconnect);
  void check_is_trans_ctrl_cmd(const ObString &sql,
                               bool &is_trans_ctrl_cmd,
                               stmt::StmtType &stmt_type);
  // Conservative fast path for the fixed set of plain session-variable
  // statements that short-connection clients issue before every query:
  //   SET SESSION time_zone='<literal>'
  //   SET SESSION sql_mode='<literal>'
  //   SET SESSION ob_query_timeout=<int literal>
  //   SET SESSION ob_trx_timeout=<int literal>
  //   SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ
  //   SET NAMES <charset>                       (plain identifier charset only)
  // Only an exact keyword sequence plus a plain literal is accepted; any other
  // shape (multi statement, comment, expression, user variable, unknown
  // variable, extra assignment, other isolation level ...) makes the caller
  // fall back to the regular parse/resolve/execute path.
  struct SetSessionFastInfo
  {
    enum VarKind
    {
      NONE = 0,
      TIME_ZONE,
      SQL_MODE,
      OB_QUERY_TIMEOUT,
      OB_TRX_TIMEOUT,
      TX_ISOLATION,
      // SET NAMES <charset> (issued by MySQL compatible clients on connect)
      SET_NAMES,
    };
    SetSessionFastInfo() : kind_(NONE), var_name_(), str_val_(), int_val_(0) {}
    void reset()
    {
      kind_ = NONE;
      var_name_.reset();
      str_val_.reset();
      int_val_ = 0;
    }
    bool is_valid() const { return NONE != kind_; }
    VarKind kind_;
    // lower case variable name, mirrors the resolver which lower cases it
    common::ObString var_name_;
    // string literal without the quoting characters, points into the request
    // packet buffer and thus stays valid for the lifetime of the statement
    common::ObString str_val_;
    // integer literal for the two timeout variables, default collation type for
    // SET NAMES
    int64_t int_val_;
  };
  void check_is_set_session_fast_cmd(const common::ObString &sql,
                                     SetSessionFastInfo &info) const;
  int do_process_set_session_fast(sql::ObSQLSessionInfo &session,
                                  const SetSessionFastInfo &info,
                                  bool has_more_result,
                                  bool &need_disconnect,
                                  bool &handled);

  void update_audit_info(const ObWaitEventStat &total_wait_desc,
                         ObAuditRecordData &record);
  int try_batched_multi_stmt_optimization(sql::ObSQLSessionInfo &session,
                                          ObSMConnection *conn,
                                          common::ObIArray<ObString> &queries,
                                          const ObMPParseStat &parse_stat,
                                          bool &optimization_done,
                                          bool &async_resp_used,
                                          bool &need_disconnect,
                                          bool is_ins_multi_val_opt);
  int deserialize_com_field_list();
  int store_params_value_to_str(ObIAllocator &allocator,
                                sql::ObSQLSessionInfo &session,
                                common::ParamStore &params);
public:
  static const int64_t MAX_SELF_OBJ_SIZE = 2.5 * 1024L;
private:
  DISALLOW_COPY_AND_ASSIGN(ObMPQuery);
private:
  //Lifecycle in process_single_stmt()
  sql::ObSqlCtx ctx_;
  sql::ObQueryRetryCtrl retry_ctrl_;
  common::ObString sql_;
  int64_t single_process_timestamp_;
  int64_t exec_start_timestamp_;
  int64_t exec_end_timestamp_;
  //Since the MySQL COM_FIELD_LIST command essentially retrieves column definition information, only the column definitions need to be returned
  bool is_com_filed_list_;
  common::ObString wild_str_;//used to save wildware string in COM_FIELD_LIST
  int64_t params_value_len_;
  char *params_value_;
}; // end of class ObMPQuery
STATIC_ASSERT(sizeof(ObMPQuery) < ObMPQuery::MAX_SELF_OBJ_SIZE, "sizeof ObMPQuery not great to 2KB");
} // end of namespace observer
} // end of namespace oceanbase
#endif /* _OBMP_QUERY_H_ */
