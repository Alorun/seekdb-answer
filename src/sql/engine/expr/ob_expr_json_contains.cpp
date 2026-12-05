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

#define USING_LOG_PREFIX SQL_ENG
#include "ob_expr_json_contains.h"
#include <optional>
#include "common/json_type/ob_json_bin.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/engine/expr/ob_expr_json_func_helper.h"
#include "sql/resolver/expr/ob_raw_expr.h"
#include "ob_expr_json_native_path.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase
{
namespace sql
{

namespace
{

constexpr uint64_t CACHE_CONTAINS_CANDIDATE = 1ULL << 32;

class JsonContainsCandidateCache : public ObExprOperatorCtx
{
public:
  static constexpr int64_t MAX_TEXT_LENGTH = 1024;
  // Only small in-row predicate JSON documents take the direct byte scan.
  static constexpr int64_t MAX_FAST_BINARY_LENGTH = 16 * 1024;
  // Bounded copy of the last scanned target used to short-circuit repeated
  // evaluations of the very same row (adaptive ANN rescans / legality recheck).
  static constexpr int64_t MAX_LAST_TARGET_LENGTH = 256;

  bool matches(const ObString &text) const
  {
    return query_.has_value() && text_.compare_equal(text);
  }

  // JSON_CONTAINS is a pure function of the target bytes and the (cached,
  // constant) candidate, so an identical target document always yields the
  // same boolean; comparing the raw datum bytes is exact, no hashing.
  bool has_last_target() const { return last_target_len_ >= 0; }
  bool same_last_target(const ObString &target) const
  {
    return last_target_len_ == target.length()
        && (target.length() == 0 || 0 == MEMCMP(last_target_buf_, target.ptr(), target.length()));
  }
  bool last_target_result() const { return last_target_result_; }
  void remember_last_target(const ObString &target, bool contains)
  {
    last_target_len_ = -1;
    last_target_result_ = contains;
    if (target.length() <= MAX_LAST_TARGET_LENGTH) {
      if (target.length() > 0) {
        MEMCPY(last_target_buf_, target.ptr(), target.length());
      }
      last_target_len_ = target.length();
    }
  }

  void assign(const ObString &text,
              std::optional<rust::Box<common::json::Query>> &query)
  {
    MEMCPY(text_buf_, text.ptr(), text.length());
    text_.assign_ptr(text_buf_, text.length());
    query_.swap(query);
    is_string_ = false;
    last_target_len_ = -1;

    // Decode the scalar with the same parser used by the general path.
    const auto root = (*query_)->root_value(false);
    if (root.status == common::json::Status::Ok
        && root.value_type == static_cast<uint8_t>(ObJsonNodeType::J_STRING)) {
      ObJsonBinCtx bin_ctx;
      ObJsonBin bin;
      const ObString binary(root.binary.size(), reinterpret_cast<const char *>(root.binary.data()));
      if (OB_SUCCESS == bin.reset(binary, 0, &bin_ctx) && bin.get_data_length() <= sizeof(string_buf_)) {
        const char *data = bin.get_data();
        const int64_t length = bin.get_data_length();
        if (length == 0 || data != nullptr) {
          if (length > 0) {
            MEMCPY(string_buf_, data, length);
          }
          string_.assign_ptr(string_buf_, length);
          is_string_ = true;
        }
      }
    }
  }

  const common::json::Query &query() const { return **query_; }
  bool is_string() const { return is_string_; }
  const ObString &string() const { return string_; }
  // The cached rust::Box must be released through the virtual hook used by
  // ObExecContext, otherwise every execution leaks its allocation.
  void destroy() override { this->~JsonContainsCandidateCache(); }

private:
  std::optional<rust::Box<common::json::Query>> query_;
  bool is_string_ = false;
  char text_buf_[MAX_TEXT_LENGTH];
  char string_buf_[MAX_TEXT_LENGTH];
  char last_target_buf_[MAX_LAST_TARGET_LENGTH];
  int64_t last_target_len_ = -1;
  bool last_target_result_ = false;
  ObString text_;
  ObString string_;
};

// Return to the general comparison for nested, mixed-type or malformed arrays.
bool contains_binary_string(const ObString &binary, const ObString &candidate, bool &contains)
{
  ObJsonBinCtx bin_ctx;
  ObJsonBin array;
  contains = false;
  if (OB_SUCCESS != array.reset(binary, 0, &bin_ctx) || array.json_type() != ObJsonNodeType::J_ARRAY) {
    return false;
  }
  const uint64_t element_count = array.element_count();
  for (uint64_t i = 0; i < element_count; ++i) {
    ObJsonBin child;
    ObIJsonBase *value = &child;
    if (OB_SUCCESS != array.get_array_element(i, value) || child.json_type() != ObJsonNodeType::J_STRING) {
      return false;
    }
    const char *data = child.get_data();
    const int64_t length = child.get_data_length();
    if (length > 0 && data == nullptr) {
      return false;
    }
    if (length == candidate.length() && (length == 0 || MEMCMP(data, candidate.ptr(), length) == 0)) {
      contains = true;
      break;
    }
  }
  return true;
}

// Resolve the in-row binary JSON payload of a JSON datum without going through
// the generic text/lob read machinery (ObTextStringIter + temp allocator),
// which is far heavier than the bounded byte scan below. Returns false when
// the datum is not a small in-row document, in which case the caller falls
// back to the general (rust) comparison path.
bool get_inrow_json_payload(const ObExpr &target, const ObString &datum_str, ObString &binary)
{
  if (!target.obj_meta_.has_lob_header()) {
    // Bare JSON binary stored directly in the datum.
    binary = datum_str;
    return true;
  }
  const ObLobLocatorV2 locator(datum_str, true);
  if (locator.is_delta_temp_lob()) {
    return false;
  }
  if (locator.is_simple()) {
    // [ObMemLobCommon][payload]: the common row-resident layout.
    binary.assign_ptr(datum_str.ptr() + ObLobLocatorV2::MEM_LOB_COMMON_HEADER_LEN,
                      static_cast<int32_t>(datum_str.length()
                                           - ObLobLocatorV2::MEM_LOB_COMMON_HEADER_LEN));
    return true;
  }
  ObString inrow_data;
  if (locator.has_inrow_data() && OB_SUCCESS == locator.get_inrow_data(inrow_data)) {
    binary = inrow_data;
    return true;
  }
  return false;
}

int try_contains_cached_string(const ObExpr &expr, ObEvalCtx &ctx, MultimodeAlloctor &allocator,
                               JsonContainsCandidateCache &cache, ObDatum &res, bool &done)
{
  INIT_SUCC(ret);
  ObExpr *target = expr.args_[0];
  ObDatum *target_datum = nullptr;
  ObDatum *candidate_datum = nullptr;
  ObString binary;
  bool contains = false;
  if (!cache.is_string() || target->datum_meta_.type_ != ObJsonType ||
      ObJsonExprHelper::is_json_partial_update_mode(expr) || ctx.exec_ctx_.get_my_session() == nullptr) {
  } else if (OB_FAIL(allocator.eval_arg(target, ctx, target_datum))) {
  } else if (target_datum->is_null()) {
  } else {
    // Key the repeat cache on the raw datum bytes so a hit avoids even the
    // locator/payload resolution work.
    const ObString target_value = target_datum->get_string();
    if (cache.has_last_target() && cache.same_last_target(target_value)) {
      res.set_int(cache.last_target_result());
      done = true;
    } else if (OB_FAIL(allocator.eval_arg(expr.args_[1], ctx, candidate_datum))) {
    } else if (candidate_datum->is_null() || !cache.matches(candidate_datum->get_string())) {
    } else if (!get_inrow_json_payload(*target, target_value, binary)
               || binary.length() > JsonContainsCandidateCache::MAX_FAST_BINARY_LENGTH
               || !contains_binary_string(binary, cache.string(), contains)) {
    } else {
      res.set_int(contains);
      cache.remember_last_target(target_value, contains);
      done = true;
    }
  }
  return ret;
}

} // namespace

ObExprJsonContains::ObExprJsonContains(ObIAllocator &alloc)
    : ObFuncExprOperator(alloc, T_FUN_SYS_JSON_CONTAINS, N_JSON_CONTAINS, MORE_THAN_ONE, VALID_FOR_GENERATED_COL, NOT_ROW_DIMENSION)
{
}

ObExprJsonContains::~ObExprJsonContains()
{
}

int ObExprJsonContains::calc_result_typeN(ObExprResType &type,
                                          ObExprResType *types_stack,
                                          int64_t param_num,
                                          ObExprTypeCtx &type_ctx) const
{
  UNUSED(type_ctx);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3)) {
    ret = OB_ERR_PARAM_SIZE;
    ObString func_name_(N_JSON_CONTAINS);
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    type.set_int32();
    type.set_precision(DEFAULT_PRECISION_FOR_BOOL);
    type.set_scale(ObAccuracy::DDL_DEFAULT_ACCURACY[ObIntType].scale_);
    for (int64_t i = 0; OB_SUCC(ret) && i < 2; i++) {
      ObObjType in_type = types_stack[i].get_type();
      if (!ob_is_string_type(in_type)) {
      } else if (OB_FAIL(ObJsonExprHelper::is_valid_for_json(types_stack, i, N_JSON_CONTAINS))) {
      }
    }
    if (OB_SUCC(ret) && param_num == 3) {
      if (OB_FAIL(ObJsonExprHelper::is_valid_for_path(types_stack, 2))) {
      }
    }
  }
  return ret;
}

int ObExprJsonContains::eval_json_contains(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res)
{
  INIT_SUCC(ret);
  bool is_null_result = false;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
  std::optional<rust::Box<common::json::Query>> json_target;
  std::optional<rust::Box<common::json::Query>> json_candidate;
  const bool cacheable = expr.arg_cnt_ == 2 && (expr.extra_ & CACHE_CONTAINS_CANDIDATE) != 0
      && ctx.exec_ctx_.is_expr_op_ctx_inited()
      && expr.expr_ctx_id_ < ctx.exec_ctx_.get_expr_op_size();
  auto *cache = cacheable ? static_cast<JsonContainsCandidateCache *>(
      ctx.exec_ctx_.get_expr_op_ctx(expr.expr_ctx_id_)) : nullptr;
  const common::json::Query *candidate = nullptr;
  bool done = false;
  if (cache != nullptr && OB_FAIL(try_contains_cached_string(
          expr, ctx, temp_allocator, *cache, res, done))) {
  } else if (done) {
    return ret;
  } else if (OB_FAIL(get_native_json_query(
          expr, ctx, temp_allocator, 0, json_target, is_null_result))) {
  } else if (!ObJsonExprHelper::is_convertible_to_json(expr.args_[1]->datum_meta_.type_)) {
    ret = OB_ERR_INVALID_TYPE_FOR_JSON;
    LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
  } else if (!is_null_result) {
    ObDatum *datum = nullptr;
    ObString text;
    if (cacheable && OB_FAIL(temp_allocator.eval_arg(expr.args_[1], ctx, datum))) {
    } else if (cache != nullptr && !datum->is_null() && cache->matches(datum->get_string())) {
      candidate = &cache->query();
    } else if (OB_FAIL(get_native_json_query(expr, ctx, temp_allocator, 1, json_candidate, is_null_result))) {
    } else if (!is_null_result) {
      candidate = &**json_candidate;
      if (cacheable && (text = datum->get_string()).length() <= JsonContainsCandidateCache::MAX_TEXT_LENGTH) {
        if (cache == nullptr && OB_FAIL(ctx.exec_ctx_.create_expr_op_ctx(expr.expr_ctx_id_, cache))) {
        } else {
          cache->assign(text, json_candidate);
          candidate = &cache->query();
        }
      }
    }
  }

  common::json::BoolResult comparison = common::json::BoolResult();
  if (!is_null_result && OB_SUCC(ret) && expr.arg_cnt_ == 3) {
    JsonPathCache ctx_cache;
    JsonPathCache *path_cache = get_native_path_cache_ctx(expr.expr_ctx_id_, &ctx.exec_ctx_);
    path_cache = ((path_cache != NULL) ? path_cache : &ctx_cache);
    ObDatum *path_data = NULL;
    if (OB_FAIL(temp_allocator.eval_arg(expr.args_[2], ctx, path_data))) {
    } else if (expr.args_[2]->datum_meta_.type_ == ObNullType || path_data->is_null()) {
      is_null_result = true;
    } else {
      ObString path_val = path_data->get_string();
      const common::json::Path *json_path = NULL;
      if (OB_FAIL(ObJsonExprHelper::get_json_or_str_data(
              expr.args_[2], ctx, temp_allocator, path_val, is_null_result))) {
      } else if (OB_FAIL(find_and_add_native_path_cache(
                     path_cache, json_path, path_val, 2, false))) {
      } else {
        comparison = (*json_target)->contains_at_path(*candidate, *json_path);
      }
    }
  } else if (!is_null_result && OB_SUCC(ret)) {
    comparison = (*json_target)->contains(*candidate);
  }

  if (OB_FAIL(ret)) {
  } else if (comparison.platform_error != OB_SUCCESS) {
    ret = comparison.platform_error;
  } else if (comparison.status != common::json::Status::Ok) {
    ret = comparison.status == common::json::Status::NumericOverflow
              ? OB_NUMERIC_OVERFLOW
              : comparison.status == common::json::Status::UnsupportedComparison
                    ? OB_OP_NOT_ALLOW : OB_ERR_INVALID_JSON_TEXT_IN_PARAM;
  } else if (comparison.is_null || is_null_result) {
    res.set_null();
  } else {
    res.set_int(static_cast<int64_t>(comparison.value));
  }
  return ret;
}

int ObExprJsonContains::cg_expr(ObExprCGCtx &expr_cg_ctx,
                                const ObRawExpr &raw_expr,
                                ObExpr &rt_expr) const
{
  UNUSED(expr_cg_ctx);
  const ObRawExpr *candidate = rt_expr.arg_cnt_ == 2 ? raw_expr.get_param_expr(1) : nullptr;
  if (rt_expr.arg_cnt_ == 2 && candidate != nullptr && candidate->is_const_raw_expr()
      && candidate->is_static_scalar_const_expr() && rt_expr.args_[1]->datum_meta_.type_ == ObVarcharType
      && !rt_expr.args_[1]->obj_meta_.has_lob_header()) {
    rt_expr.extra_ |= CACHE_CONTAINS_CANDIDATE;
  }
  rt_expr.eval_func_ = eval_json_contains;
  return OB_SUCCESS;
}

}
}
