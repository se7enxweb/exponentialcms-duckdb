// SPDX-License-Identifier: MIT OR LGPL-2.1-or-later OR GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 7x (se7enx.com)
//
// Table functions over the content REST API of an Exponential site (/api/content/v1):
// exp_children, exp_search, exp_content, exp_resolve and exp_classes, plus the secret type "exponential".

#define DUCKDB_EXTENSION_MAIN

#include "exponentialcms_extension.hpp"

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "yyjson.h"

#include <cstdlib>
#include <cstring>

#ifndef EXT_VERSION_EXPONENTIALCMS
#define EXT_VERSION_EXPONENTIALCMS "0.0.1"
#endif

namespace duckdb {

//===--------------------------------------------------------------------===//
// JSON helpers
//===--------------------------------------------------------------------===//

struct ExpJsonDoc {
	explicit ExpJsonDoc(yyjson_doc *doc_p) : doc(doc_p) {
	}
	~ExpJsonDoc() {
		if (doc) {
			yyjson_doc_free(doc);
		}
	}
	ExpJsonDoc(const ExpJsonDoc &) = delete;
	ExpJsonDoc &operator=(const ExpJsonDoc &) = delete;

	yyjson_val *Root() const {
		return doc ? yyjson_doc_get_root(doc) : nullptr;
	}

	yyjson_doc *doc;
};

static shared_ptr<ExpJsonDoc> ExpParseJson(const string &body, const string &url) {
	yyjson_read_err err;
	auto doc = yyjson_read_opts(const_cast<char *>(body.c_str()), body.size(), 0, nullptr, &err);
	if (!doc) {
		throw IOException("exponentialcms: the answer of " + url + " is not JSON (" + string(err.msg ? err.msg : "?") +
		                  ")");
	}
	return make_shared_ptr<ExpJsonDoc>(doc);
}

static yyjson_val *ExpGet(yyjson_val *obj, const char *key) {
	if (!obj || !yyjson_is_obj(obj)) {
		return nullptr;
	}
	return yyjson_obj_get(obj, key);
}

static string ExpStr(yyjson_val *val) {
	if (!val || !yyjson_is_str(val)) {
		return string();
	}
	return string(yyjson_get_str(val), yyjson_get_len(val));
}

static string ExpWriteJson(yyjson_val *val) {
	size_t len = 0;
	char *out = yyjson_val_write(val, 0, &len);
	if (!out) {
		return string();
	}
	string result(out, len);
	free(out);
	return result;
}

static bool ExpInt(yyjson_val *val, int64_t &out) {
	if (!val) {
		return false;
	}
	if (yyjson_is_uint(val)) {
		out = static_cast<int64_t>(yyjson_get_uint(val));
		return true;
	}
	if (yyjson_is_sint(val)) {
		out = yyjson_get_sint(val);
		return true;
	}
	if (yyjson_is_real(val)) {
		out = static_cast<int64_t>(yyjson_get_real(val));
		return true;
	}
	if (yyjson_is_str(val)) {
		auto s = ExpStr(val);
		if (s.empty()) {
			return false;
		}
		char *end = nullptr;
		auto v = strtoll(s.c_str(), &end, 10);
		if (end && *end == '\0') {
			out = v;
			return true;
		}
	}
	return false;
}

//! Days since 1970-01-01 of a civil date (proleptic Gregorian calendar).
static int64_t ExpDaysFromCivil(int64_t y, int64_t m, int64_t d) {
	y -= m <= 2 ? 1 : 0;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const int64_t yoe = y - era * 400;
	const int64_t mp = m > 2 ? m - 3 : m + 9;
	const int64_t doy = (153 * mp + 2) / 5 + d - 1;
	const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static bool ExpDigits(const string &s, idx_t pos, idx_t count, int64_t &out) {
	if (pos + count > s.size()) {
		return false;
	}
	int64_t v = 0;
	for (idx_t i = pos; i < pos + count; i++) {
		if (s[i] < '0' || s[i] > '9') {
			return false;
		}
		v = v * 10 + (s[i] - '0');
	}
	out = v;
	return true;
}

//! Parses an ISO 8601 date-time as the API writes it (2022-10-19T02:14:25-07:00) into microseconds since the epoch.
static bool ExpParseIsoMicros(const string &s, int64_t &micros) {
	int64_t y, mo, d, h = 0, mi = 0, se = 0;
	if (!ExpDigits(s, 0, 4, y) || s.size() < 10 || s[4] != '-' || !ExpDigits(s, 5, 2, mo) || s[7] != '-' ||
	    !ExpDigits(s, 8, 2, d)) {
		return false;
	}
	idx_t pos = 10;
	int64_t frac = 0;
	int64_t offset = 0;
	if (pos < s.size() && (s[pos] == 'T' || s[pos] == ' ')) {
		if (!ExpDigits(s, pos + 1, 2, h) || s.size() < pos + 9 || s[pos + 3] != ':' ||
		    !ExpDigits(s, pos + 4, 2, mi) || s[pos + 6] != ':' || !ExpDigits(s, pos + 7, 2, se)) {
			return false;
		}
		pos += 9;
		if (pos < s.size() && s[pos] == '.') {
			pos++;
			int64_t scale = 100000;
			while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
				frac += (s[pos] - '0') * scale;
				scale /= 10;
				pos++;
			}
		}
		if (pos < s.size()) {
			if (s[pos] == 'Z' || s[pos] == 'z') {
				pos++;
			} else if (s[pos] == '+' || s[pos] == '-') {
				int64_t oh, om = 0;
				if (!ExpDigits(s, pos + 1, 2, oh)) {
					return false;
				}
				idx_t mpos = pos + 3;
				if (mpos < s.size() && s[mpos] == ':') {
					mpos++;
				}
				ExpDigits(s, mpos, 2, om);
				offset = (oh * 3600 + om * 60) * (s[pos] == '-' ? -1 : 1);
			}
		}
	}
	if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) {
		return false;
	}
	auto days = ExpDaysFromCivil(y, mo, d);
	micros = ((days * 86400 + h * 3600 + mi * 60 + se) - offset) * 1000000 + frac;
	return true;
}

//===--------------------------------------------------------------------===//
// HTTP
//===--------------------------------------------------------------------===//

static string ExpUrlEncode(const string &input) {
	static const char *hex = "0123456789ABCDEF";
	string result;
	for (unsigned char c : input) {
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
		    c == '.' || c == '~') {
			result += static_cast<char>(c);
		} else {
			result += '%';
			result += hex[c >> 4];
			result += hex[c & 15];
		}
	}
	return result;
}

//! Accepts https://site, https://site/ or https://site/api/content/v1 and returns the API base without a slash.
static string ExpApiBase(const string &base_url) {
	auto base = base_url;
	StringUtil::Trim(base);
	while (!base.empty() && base.back() == '/') {
		base.pop_back();
	}
	if (base.empty()) {
		throw InvalidInputException("exponentialcms: base_url must not be empty");
	}
	if (!StringUtil::StartsWith(base, "http://") && !StringUtil::StartsWith(base, "https://")) {
		throw InvalidInputException("exponentialcms: base_url must start with http:// or https:// (got '%s')", base);
	}
	if (base.find("/api/content/v") == string::npos) {
		base += "/api/content/v1";
	}
	return base;
}

struct ExpResponse {
	int status = 0;
	string body;
};

static ExpResponse ExpHttpGet(ClientContext &context, const string &url, const string &token) {
	if (StringUtil::StartsWith(url, "https://")) {
		// The built-in client speaks plain HTTP only; httpfs brings TLS.
		ExtensionHelper::TryAutoLoadExtension(context, "httpfs");
	}
	auto &http_util = HTTPUtil::Get(*context.db);
	auto params = http_util.InitializeParameters(context, url);
	HTTPHeaders headers;
	headers.Insert("Accept", "application/json");
	headers.Insert("User-Agent", string("exponentialcms-duckdb/") + EXT_VERSION_EXPONENTIALCMS);
	if (!token.empty()) {
		headers.Insert("Authorization", "Bearer " + token);
	}
	GetRequestInfo request(url, headers, *params, nullptr, nullptr);
	request.try_request = true;
	unique_ptr<HTTPResponse> response;
	try {
		response = http_util.Request(request);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		throw IOException("exponentialcms: GET " + url + " failed: " + error.RawMessage() +
		                  (StringUtil::StartsWith(url, "https://") ? " (HTTPS needs the httpfs extension: INSTALL httpfs; LOAD httpfs;)" : ""));
	}
	if (!response) {
		throw IOException("exponentialcms: GET " + url + " returned no response");
	}
	if (response->HasRequestError()) {
		throw IOException("exponentialcms: GET " + url + " failed: " + response->GetRequestError());
	}
	ExpResponse result;
	result.status = static_cast<int>(response->status);
	result.body = std::move(response->body);
	return result;
}

//! Turns an error answer (RFC 9457 problem details) into an exception.
[[noreturn]] static void ExpThrowProblem(const ExpResponse &response, const string &url) {
	string message = "exponentialcms: GET " + url + " answered " + to_string(response.status);
	yyjson_read_err err;
	auto doc = yyjson_read_opts(const_cast<char *>(response.body.c_str()), response.body.size(), 0, nullptr, &err);
	if (doc) {
		auto root = yyjson_doc_get_root(doc);
		auto title = ExpStr(ExpGet(root, "title"));
		auto detail = ExpStr(ExpGet(root, "detail"));
		auto code = ExpStr(ExpGet(root, "code"));
		if (!title.empty()) {
			message += " " + title;
		}
		if (!code.empty()) {
			message += " [" + code + "]";
		}
		if (!detail.empty()) {
			message += ": " + detail;
		}
		yyjson_doc_free(doc);
	}
	if (response.status == 401 || response.status == 403) {
		message += " (sign in with CREATE SECRET (TYPE exponential, TOKEN 'expk_...', SCOPE '<site url>'))";
	}
	throw IOException(message);
}

static string ExpLookupToken(ClientContext &context, const string &url) {
	// The secret with the longest scope that is a prefix of the URL wins.
	auto &secret_manager = SecretManager::Get(context);
	auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
	auto match = secret_manager.LookupSecret(transaction, url, "exponential");
	if (!match.HasMatch()) {
		return string();
	}
	auto &secret = match.GetSecret().Cast<KeyValueSecret>();
	Value value;
	if (secret.TryGetValue("token", value) && !value.IsNull()) {
		return value.ToString();
	}
	return string();
}

//===--------------------------------------------------------------------===//
// Bind data
//===--------------------------------------------------------------------===//

enum class ExpOp : uint8_t { CHILDREN, SEARCH, CONTENT, RESOLVE, CLASSES };

enum class ExpFlatType : uint8_t { VARCHAR, BIGINT, DOUBLE, BOOLEAN, TIMESTAMP, JSON };

struct ExpFlatField {
	string identifier;
	ExpFlatType type;
};

// The columns of a content row, in this order.
enum ExpCol : idx_t {
	COL_ID = 0,
	COL_REMOTE_ID,
	COL_CLASS_IDENTIFIER,
	COL_CLASS_NAME,
	COL_NAME,
	COL_LANGUAGE,
	COL_LANGUAGES,
	COL_MAIN_LANGUAGE,
	COL_PUBLISHED,
	COL_MODIFIED,
	COL_OWNER_ID,
	COL_SECTION_ID,
	COL_MAIN_LOCATION_ID,
	COL_LOCATION_ID,
	COL_PARENT_LOCATION_ID,
	COL_DEPTH,
	COL_PATH_STRING,
	COL_PRIORITY,
	COL_HIDDEN,
	COL_INVISIBLE,
	COL_URL_ALIAS,
	COL_URL,
	COL_HREF,
	COL_FIELDS,
	COL_COUNT
};

static const char *const EXP_COLUMN_NAMES[] = {
    "id",          "remote_id",        "class_identifier",   "class_name",  "name",          "language",
    "languages",   "main_language",    "published",          "modified",    "owner_id",      "section_id",
    "main_location_id", "location_id", "parent_location_id", "depth",       "path_string",   "priority",
    "hidden",      "invisible",        "url_alias",          "url",         "href",          "fields"};

static LogicalType ExpColumnType(idx_t col) {
	switch (col) {
	case COL_ID:
	case COL_OWNER_ID:
	case COL_SECTION_ID:
	case COL_MAIN_LOCATION_ID:
	case COL_LOCATION_ID:
	case COL_PARENT_LOCATION_ID:
		return LogicalType::BIGINT;
	case COL_DEPTH:
	case COL_PRIORITY:
		return LogicalType::INTEGER;
	case COL_LANGUAGES:
		return LogicalType::LIST(LogicalType::VARCHAR);
	case COL_PUBLISHED:
	case COL_MODIFIED:
		return LogicalType::TIMESTAMP_TZ;
	case COL_HIDDEN:
	case COL_INVISIBLE:
		return LogicalType::BOOLEAN;
	case COL_FIELDS:
		return LogicalType::JSON();
	default:
		return LogicalType::VARCHAR;
	}
}

static LogicalType ExpFlatLogicalType(ExpFlatType type) {
	switch (type) {
	case ExpFlatType::BIGINT:
		return LogicalType::BIGINT;
	case ExpFlatType::DOUBLE:
		return LogicalType::DOUBLE;
	case ExpFlatType::BOOLEAN:
		return LogicalType::BOOLEAN;
	case ExpFlatType::TIMESTAMP:
		return LogicalType::TIMESTAMP_TZ;
	case ExpFlatType::JSON:
		return LogicalType::JSON();
	default:
		return LogicalType::VARCHAR;
	}
}

static ExpFlatType ExpFlatTypeFromDatatype(const string &datatype) {
	auto dt = StringUtil::Lower(datatype);
	if (dt == "ezstring" || dt == "eztext" || dt == "ezemail" || dt == "ezisbn" || dt == "ezidentifier") {
		return ExpFlatType::VARCHAR;
	}
	if (dt == "ezinteger") {
		return ExpFlatType::BIGINT;
	}
	if (dt == "ezfloat") {
		return ExpFlatType::DOUBLE;
	}
	if (dt == "ezboolean") {
		return ExpFlatType::BOOLEAN;
	}
	if (dt == "ezdate" || dt == "ezdatetime") {
		return ExpFlatType::TIMESTAMP;
	}
	return ExpFlatType::JSON;
}

static ExpFlatType ExpFlatTypeFromValue(yyjson_val *val) {
	if (!val) {
		return ExpFlatType::JSON;
	}
	if (yyjson_is_str(val)) {
		return ExpFlatType::VARCHAR;
	}
	if (yyjson_is_bool(val)) {
		return ExpFlatType::BOOLEAN;
	}
	if (yyjson_is_int(val)) {
		return ExpFlatType::BIGINT;
	}
	if (yyjson_is_real(val)) {
		return ExpFlatType::DOUBLE;
	}
	return ExpFlatType::JSON;
}

struct ExpBindData : public TableFunctionData {
	ExpOp op = ExpOp::CHILDREN;
	string api_base;
	string token;
	int64_t location_id = 0;
	int64_t content_id = 0;
	string query;
	string path;
	int64_t depth = 0;
	string classes;
	string lang;
	string sort;
	string order;
	int64_t parent = 0;
	int64_t page_size = 50;
	int64_t max_rows = -1;
	string image_aliases;
	bool flatten = false;
	vector<ExpFlatField> flat_fields;
	//! For exp_content / exp_resolve with flatten: the answer read during the bind, reused by the scan
	string prefetched_body;
	bool prefetched = false;
	//! Filter pushdown: a lower bound on modified lets a scan sorted by MODIFIED DESC stop early
	bool has_modified_bound = false;
	bool modified_bound_strict = false;
	int64_t modified_bound = 0;
	//! What was pushed into the request, for EXPLAIN-like diagnostics in tests
	vector<string> pushed;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ExpBindData>(*this);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<ExpBindData>();
		return op == other.op && api_base == other.api_base && location_id == other.location_id &&
		       content_id == other.content_id && query == other.query && path == other.path &&
		       depth == other.depth && classes == other.classes && lang == other.lang && sort == other.sort &&
		       order == other.order && parent == other.parent && page_size == other.page_size &&
		       max_rows == other.max_rows && flatten == other.flatten;
	}
};

static void ExpAddParam(string &url, const char *name, const string &value) {
	if (value.empty()) {
		return;
	}
	url += url.find('?') == string::npos ? '?' : '&';
	url += name;
	url += '=';
	url += ExpUrlEncode(value);
}

//! The URL of one request; page_limit 0 means the page size of the bind data.
static string ExpRequestUrl(const ExpBindData &bind, const string &cursor, int64_t page_limit = 0) {
	string url;
	auto limit = page_limit > 0 ? page_limit : bind.page_size;
	switch (bind.op) {
	case ExpOp::CHILDREN:
		url = bind.api_base + "/locations/" + to_string(bind.location_id) + "/children";
		ExpAddParam(url, "limit", to_string(limit));
		if (bind.depth > 0) {
			ExpAddParam(url, "depth", to_string(bind.depth));
		}
		ExpAddParam(url, "class", bind.classes);
		ExpAddParam(url, "sort", bind.sort);
		ExpAddParam(url, "order", bind.order);
		break;
	case ExpOp::SEARCH:
		url = bind.api_base + "/search";
		ExpAddParam(url, "q", bind.query);
		ExpAddParam(url, "limit", to_string(limit));
		ExpAddParam(url, "class", bind.classes);
		if (bind.parent > 0) {
			ExpAddParam(url, "parentLocationId", to_string(bind.parent));
		}
		break;
	case ExpOp::CONTENT:
		url = bind.api_base + "/content/" + to_string(bind.content_id);
		break;
	case ExpOp::RESOLVE:
		url = bind.api_base + "/resolve";
		ExpAddParam(url, "path", bind.path.empty() ? string("/") : bind.path);
		break;
	case ExpOp::CLASSES:
		url = bind.api_base + "/classes";
		break;
	}
	if (bind.op != ExpOp::CLASSES) {
		ExpAddParam(url, "lang", bind.lang);
		ExpAddParam(url, "imageAliases", bind.image_aliases);
	}
	ExpAddParam(url, "cursor", cursor);
	return url;
}

static void ExpAddContentColumns(vector<LogicalType> &return_types, vector<Identifier> &names) {
	for (idx_t col = 0; col < COL_COUNT; col++) {
		names.emplace_back(EXP_COLUMN_NAMES[col]);
		return_types.push_back(ExpColumnType(col));
	}
}

static void ExpAddFlatColumns(ExpBindData &bind, vector<LogicalType> &return_types, vector<Identifier> &names) {
	case_insensitive_set_t taken;
	for (idx_t col = 0; col < COL_COUNT; col++) {
		taken.insert(EXP_COLUMN_NAMES[col]);
	}
	for (auto &field : bind.flat_fields) {
		auto name = field.identifier;
		if (taken.find(name) != taken.end()) {
			name = "field_" + name;
		}
		taken.insert(name);
		names.emplace_back(name);
		return_types.push_back(ExpFlatLogicalType(field.type));
	}
}

static void ExpFlatFromItem(ExpBindData &bind, yyjson_val *item) {
	auto fields = ExpGet(item, "fields");
	if (!fields || !yyjson_is_obj(fields)) {
		return;
	}
	size_t idx, max;
	yyjson_val *key, *val;
	yyjson_obj_foreach(fields, idx, max, key, val) {
		bind.flat_fields.push_back({ExpStr(key), ExpFlatTypeFromValue(val)});
	}
}

//! Works out the typed columns of flatten := true: from the class definition when the schema is readable,
//! otherwise from the fields of a first item.
static void ExpResolveFlatFields(ClientContext &context, ExpBindData &bind) {
	if (bind.op == ExpOp::CONTENT || bind.op == ExpOp::RESOLVE) {
		auto url = ExpRequestUrl(bind, string());
		auto response = ExpHttpGet(context, url, bind.token);
		if (response.status == 404) {
			bind.prefetched = true;
			bind.prefetched_body.clear();
			return;
		}
		if (response.status < 200 || response.status >= 300) {
			ExpThrowProblem(response, url);
		}
		auto doc = ExpParseJson(response.body, url);
		ExpFlatFromItem(bind, doc->Root());
		bind.prefetched = true;
		bind.prefetched_body = std::move(response.body);
		return;
	}
	if (bind.classes.empty() || bind.classes.find(',') != string::npos) {
		throw InvalidInputException("exponentialcms: flatten := true needs exactly one class (class := 'article')");
	}
	auto class_url = bind.api_base + "/classes/" + ExpUrlEncode(bind.classes);
	auto response = ExpHttpGet(context, class_url, bind.token);
	if (response.status >= 200 && response.status < 300) {
		auto doc = ExpParseJson(response.body, class_url);
		auto fields = ExpGet(doc->Root(), "fields");
		if (fields && yyjson_is_arr(fields)) {
			size_t idx, max;
			yyjson_val *field;
			yyjson_arr_foreach(fields, idx, max, field) {
				bind.flat_fields.push_back(
				    {ExpStr(ExpGet(field, "identifier")), ExpFlatTypeFromDatatype(ExpStr(ExpGet(field, "datatype")))});
			}
			return;
		}
	} else if (response.status != 401 && response.status != 403) {
		ExpThrowProblem(response, class_url);
	}
	// The schema is for signed-in requests only: infer the columns from the first item.
	auto probe_url = ExpRequestUrl(bind, string(), 1);
	auto probe = ExpHttpGet(context, probe_url, bind.token);
	if (probe.status < 200 || probe.status >= 300) {
		ExpThrowProblem(probe, probe_url);
	}
	auto doc = ExpParseJson(probe.body, probe_url);
	auto items = ExpGet(doc->Root(), "items");
	if (items && yyjson_is_arr(items) && yyjson_arr_size(items) > 0) {
		ExpFlatFromItem(bind, yyjson_arr_get_first(items));
	}
}

static void ExpReadNamedParameters(ExpBindData &bind, TableFunctionBindInput &input) {
	for (auto &kv : input.named_parameters) {
		auto name = StringUtil::Lower(kv.first.GetIdentifierName());
		auto &value = kv.second;
		if (value.IsNull()) {
			continue;
		}
		if (name == "depth") {
			bind.depth = value.GetValue<int64_t>();
		} else if (name == "class") {
			bind.classes = value.ToString();
		} else if (name == "lang") {
			bind.lang = value.ToString();
		} else if (name == "sort") {
			bind.sort = StringUtil::Upper(value.ToString());
		} else if (name == "direction") {
			bind.order = StringUtil::Upper(value.ToString());
		} else if (name == "parent") {
			bind.parent = value.GetValue<int64_t>();
		} else if (name == "page_size") {
			bind.page_size = value.GetValue<int64_t>();
		} else if (name == "max_rows") {
			bind.max_rows = value.GetValue<int64_t>();
		} else if (name == "image_aliases") {
			bind.image_aliases = value.ToString();
		} else if (name == "flatten") {
			bind.flatten = value.GetValue<bool>();
		}
	}
	if (bind.page_size < 1) {
		throw InvalidInputException("exponentialcms: page_size must be at least 1");
	}
	if (bind.depth < 0 || bind.depth > 10) {
		throw InvalidInputException("exponentialcms: depth must be between 1 and 10");
	}
	if (!bind.order.empty() && bind.order != "ASC" && bind.order != "DESC") {
		throw InvalidInputException("exponentialcms: direction must be ASC or DESC");
	}
}

static unique_ptr<FunctionData> ExpContentBindCommon(ClientContext &context, TableFunctionBindInput &input,
                                                     vector<LogicalType> &return_types, vector<Identifier> &names,
                                                     ExpOp op) {
	auto bind = make_uniq<ExpBindData>();
	bind->op = op;
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("exponentialcms: base_url must not be NULL");
	}
	bind->api_base = ExpApiBase(input.inputs[0].ToString());
	if (input.inputs.size() < 2 || input.inputs[1].IsNull()) {
		throw InvalidInputException("exponentialcms: the second argument must not be NULL");
	}
	switch (op) {
	case ExpOp::CHILDREN:
		bind->location_id = input.inputs[1].GetValue<int64_t>();
		if (input.inputs.size() > 2 && !input.inputs[2].IsNull()) {
			bind->depth = input.inputs[2].GetValue<int64_t>();
		}
		break;
	case ExpOp::SEARCH:
		bind->query = input.inputs[1].ToString();
		break;
	case ExpOp::CONTENT:
		bind->content_id = input.inputs[1].GetValue<int64_t>();
		break;
	case ExpOp::RESOLVE:
		bind->path = input.inputs[1].ToString();
		break;
	default:
		break;
	}
	ExpReadNamedParameters(*bind, input);
	bind->token = ExpLookupToken(context, bind->api_base + "/");
	ExpAddContentColumns(return_types, names);
	if (bind->flatten) {
		ExpResolveFlatFields(context, *bind);
		ExpAddFlatColumns(*bind, return_types, names);
	}
	return std::move(bind);
}

static unique_ptr<FunctionData> ExpChildrenBind(ClientContext &context, TableFunctionBindInput &input,
                                                vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ExpContentBindCommon(context, input, return_types, names, ExpOp::CHILDREN);
}

static unique_ptr<FunctionData> ExpSearchBind(ClientContext &context, TableFunctionBindInput &input,
                                              vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ExpContentBindCommon(context, input, return_types, names, ExpOp::SEARCH);
}

static unique_ptr<FunctionData> ExpContentBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ExpContentBindCommon(context, input, return_types, names, ExpOp::CONTENT);
}

static unique_ptr<FunctionData> ExpResolveBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	return ExpContentBindCommon(context, input, return_types, names, ExpOp::RESOLVE);
}

static LogicalType ExpClassFieldType() {
	child_list_t<LogicalType> children;
	children.emplace_back(Identifier("identifier"), LogicalType::VARCHAR);
	children.emplace_back(Identifier("name"), LogicalType::VARCHAR);
	children.emplace_back(Identifier("datatype"), LogicalType::VARCHAR);
	children.emplace_back(Identifier("required"), LogicalType::BOOLEAN);
	children.emplace_back(Identifier("translatable"), LogicalType::BOOLEAN);
	children.emplace_back(Identifier("searchable"), LogicalType::BOOLEAN);
	return LogicalType::STRUCT(std::move(children));
}

static unique_ptr<FunctionData> ExpClassesBind(ClientContext &context, TableFunctionBindInput &input,
                                               vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto bind = make_uniq<ExpBindData>();
	bind->op = ExpOp::CLASSES;
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("exponentialcms: base_url must not be NULL");
	}
	bind->api_base = ExpApiBase(input.inputs[0].ToString());
	bind->token = ExpLookupToken(context, bind->api_base + "/");
	names.emplace_back("identifier");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("name");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("description");
	return_types.push_back(LogicalType::VARCHAR);
	names.emplace_back("container");
	return_types.push_back(LogicalType::BOOLEAN);
	names.emplace_back("field_count");
	return_types.push_back(LogicalType::INTEGER);
	names.emplace_back("fields");
	return_types.push_back(LogicalType::LIST(ExpClassFieldType()));
	names.emplace_back("items_href");
	return_types.push_back(LogicalType::VARCHAR);
	return std::move(bind);
}

//===--------------------------------------------------------------------===//
// Filter pushdown
//===--------------------------------------------------------------------===//

static bool ExpColumnName(const LogicalGet &get, const Expression &expr, string &name) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	auto &colref = expr.Cast<BoundColumnRefExpression>();
	try {
		auto &index = get.GetColumnIndex(colref.Binding());
		if (index.IsVirtualColumn() || index.IsRowIdColumn()) {
			return false;
		}
		auto primary = index.GetPrimaryIndex();
		if (primary >= get.names.size()) {
			return false;
		}
		name = get.names[primary].GetIdentifierName();
		return true;
	} catch (std::exception &) {
		return false;
	}
}

static ExpressionType ExpFlipComparison(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_GREATERTHAN:
		return ExpressionType::COMPARE_LESSTHAN;
	case ExpressionType::COMPARE_LESSTHAN:
		return ExpressionType::COMPARE_GREATERTHAN;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return ExpressionType::COMPARE_LESSTHANOREQUALTO;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	default:
		return type;
	}
}

static bool ExpTimestampMicros(const Value &value, int64_t &micros) {
	if (value.IsNull()) {
		return false;
	}
	switch (value.type().id()) {
	case LogicalTypeId::TIMESTAMP_TZ:
		micros = value.GetValue<timestamp_tz_t>().value;
		return true;
	case LogicalTypeId::TIMESTAMP:
		micros = value.GetValue<timestamp_t>().value;
		return true;
	default:
		return false;
	}
}

//! Moves what the API can answer into the request. Every filter stays in the plan, so DuckDB checks each row again:
//! a pushed filter can only make the answer smaller, never wrong.
static void ExpPushdownComplexFilter(ClientContext &context, LogicalGet &get, FunctionData *bind_data_p,
                                     vector<unique_ptr<Expression>> &filters) {
	auto &bind = bind_data_p->Cast<ExpBindData>();
	if (bind.op != ExpOp::CHILDREN && bind.op != ExpOp::SEARCH) {
		return;
	}
	for (auto &filter : filters) {
		auto &expr = *filter;
		if (BoundComparisonExpression::IsComparison(expr)) {
			if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
				continue;
			}
			auto &comp = expr.Cast<BoundFunctionExpression>();
			auto &left = BoundComparisonExpression::Left(comp);
			auto &right = BoundComparisonExpression::Right(comp);
			auto type = expr.GetExpressionType();
			string column;
			Value constant;
			if (right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT && ExpColumnName(get, left, column)) {
				constant = right.Cast<BoundConstantExpression>().GetValue();
			} else if (left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
			           ExpColumnName(get, right, column)) {
				constant = left.Cast<BoundConstantExpression>().GetValue();
				type = ExpFlipComparison(type);
			} else {
				continue;
			}
			if (constant.IsNull()) {
				continue;
			}
			if (type == ExpressionType::COMPARE_EQUAL && column == "class_identifier" && bind.classes.empty()) {
				bind.classes = constant.ToString();
				bind.pushed.push_back("class=" + bind.classes);
			} else if (type == ExpressionType::COMPARE_EQUAL && column == "language" && bind.lang.empty()) {
				bind.lang = constant.ToString();
				bind.pushed.push_back("lang=" + bind.lang);
			} else if (type == ExpressionType::COMPARE_EQUAL && column == "parent_location_id" &&
			           bind.op == ExpOp::SEARCH && bind.parent == 0) {
				int64_t parent = 0;
				try {
					parent = constant.GetValue<int64_t>();
				} catch (std::exception &) {
					parent = 0;
				}
				if (parent > 0) {
					bind.parent = parent;
					bind.pushed.push_back("parentLocationId=" + to_string(parent));
				}
			} else if ((type == ExpressionType::COMPARE_GREATERTHAN ||
			            type == ExpressionType::COMPARE_GREATERTHANOREQUALTO) &&
			           column == "modified" && bind.op == ExpOp::CHILDREN && bind.sort.empty()) {
				int64_t micros;
				if (ExpTimestampMicros(constant, micros)) {
					bind.sort = "MODIFIED";
					bind.order = "DESC";
					bind.has_modified_bound = true;
					bind.modified_bound = micros;
					bind.modified_bound_strict = type == ExpressionType::COMPARE_GREATERTHAN;
					bind.pushed.push_back("sort=MODIFIED&order=DESC (stop below the bound)");
				}
			}
		} else if (expr.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
		           expr.GetExpressionType() == ExpressionType::COMPARE_IN) {
			auto &op = expr.Cast<BoundOperatorExpression>();
			auto &children = op.GetChildren();
			string column;
			if (children.size() < 2 || !ExpColumnName(get, *children[0], column) || column != "class_identifier" ||
			    !bind.classes.empty()) {
				continue;
			}
			vector<string> values;
			bool all_constant = true;
			for (idx_t i = 1; i < children.size(); i++) {
				if (children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
					all_constant = false;
					break;
				}
				auto &value = children[i]->Cast<BoundConstantExpression>().GetValue();
				if (!value.IsNull()) {
					values.push_back(value.ToString());
				}
			}
			if (all_constant && !values.empty()) {
				bind.classes = StringUtil::Join(values, ",");
				bind.pushed.push_back("class=" + bind.classes);
			}
		}
	}
}

//===--------------------------------------------------------------------===//
// Scan
//===--------------------------------------------------------------------===//

struct ExpGlobalState : public GlobalTableFunctionState {
	vector<column_t> column_ids;
	shared_ptr<ExpJsonDoc> doc;
	yyjson_val *items = nullptr;
	size_t item_index = 0;
	size_t item_count = 0;
	string next_cursor;
	bool started = false;
	bool finished = false;
	int64_t rows_emitted = 0;
};

static unique_ptr<GlobalTableFunctionState> ExpInitGlobal(ClientContext &context, TableFunctionInitInput &input) {
	auto state = make_uniq<ExpGlobalState>();
	state->column_ids = input.column_ids;
	return std::move(state);
}

//! Reads the next page (or the single object); returns false when there is nothing more.
static bool ExpFetchPage(ClientContext &context, const ExpBindData &bind, ExpGlobalState &state) {
	if (state.finished) {
		return false;
	}
	string body;
	string url;
	int status = 200;
	if (!state.started && bind.prefetched) {
		body = bind.prefetched_body;
		status = body.empty() ? 404 : 200;
		url = ExpRequestUrl(bind, string());
	} else {
		if (state.started && state.next_cursor.empty()) {
			state.finished = true;
			return false;
		}
		url = ExpRequestUrl(bind, state.next_cursor);
		auto response = ExpHttpGet(context, url, bind.token);
		status = response.status;
		if (status == 404 && (bind.op == ExpOp::CONTENT || bind.op == ExpOp::RESOLVE)) {
			body.clear();
		} else if (status < 200 || status >= 300) {
			ExpThrowProblem(response, url);
		} else {
			body = std::move(response.body);
		}
	}
	state.started = true;
	state.item_index = 0;
	state.item_count = 0;
	state.items = nullptr;
	state.next_cursor.clear();
	if (status == 404 || body.empty()) {
		state.finished = true;
		return false;
	}
	state.doc = ExpParseJson(body, url);
	auto root = state.doc->Root();
	if (bind.op == ExpOp::CONTENT || bind.op == ExpOp::RESOLVE) {
		state.items = root;
		state.item_count = 1;
		state.finished = true; // one object, no further page
		return true;
	}
	auto items = ExpGet(root, "items");
	if (!items || !yyjson_is_arr(items)) {
		throw IOException("exponentialcms: the answer of " + url + " has no items list");
	}
	state.items = items;
	state.item_count = yyjson_arr_size(items);
	if (bind.op != ExpOp::CLASSES) {
		state.next_cursor = ExpStr(ExpGet(root, "nextCursor"));
	}
	if (state.next_cursor.empty()) {
		state.finished = true;
	}
	return state.item_count > 0;
}

static yyjson_val *ExpCurrentItem(ExpGlobalState &state) {
	if (state.items && yyjson_is_arr(state.items)) {
		return yyjson_arr_get(state.items, state.item_index);
	}
	return state.items;
}

static Value ExpVarchar(yyjson_val *val) {
	if (!val || yyjson_is_null(val)) {
		return Value(LogicalType::VARCHAR);
	}
	if (yyjson_is_str(val)) {
		return Value(ExpStr(val));
	}
	return Value(ExpWriteJson(val));
}

static Value ExpBigint(yyjson_val *val) {
	int64_t out;
	if (ExpInt(val, out)) {
		return Value::BIGINT(out);
	}
	return Value(LogicalType::BIGINT);
}

static Value ExpInteger(yyjson_val *val) {
	int64_t out;
	if (ExpInt(val, out)) {
		return Value::INTEGER(static_cast<int32_t>(out));
	}
	return Value(LogicalType::INTEGER);
}

static Value ExpBoolean(yyjson_val *val) {
	if (val && yyjson_is_bool(val)) {
		return Value::BOOLEAN(yyjson_get_bool(val));
	}
	return Value(LogicalType::BOOLEAN);
}

static Value ExpTimestamp(yyjson_val *val) {
	if (val && yyjson_is_str(val)) {
		int64_t micros;
		if (ExpParseIsoMicros(ExpStr(val), micros)) {
			return Value::TIMESTAMPTZ(timestamp_tz_t(micros));
		}
	} else if (val && yyjson_is_int(val)) {
		int64_t seconds;
		if (ExpInt(val, seconds)) {
			return Value::TIMESTAMPTZ(timestamp_tz_t(seconds * 1000000));
		}
	}
	return Value(LogicalType::TIMESTAMP_TZ);
}

static Value ExpJsonValue(yyjson_val *val) {
	if (!val || yyjson_is_null(val)) {
		return Value(LogicalType::JSON());
	}
	Value result(ExpWriteJson(val));
	return result.DefaultCastAs(LogicalType::JSON());
}

static Value ExpFlatValue(yyjson_val *val, ExpFlatType type) {
	switch (type) {
	case ExpFlatType::VARCHAR:
		return ExpVarchar(val);
	case ExpFlatType::BIGINT:
		return ExpBigint(val);
	case ExpFlatType::DOUBLE:
		if (val && yyjson_is_num(val)) {
			return Value::DOUBLE(yyjson_get_num(val));
		}
		return Value(LogicalType::DOUBLE);
	case ExpFlatType::BOOLEAN:
		return ExpBoolean(val);
	case ExpFlatType::TIMESTAMP:
		return ExpTimestamp(val);
	default:
		return ExpJsonValue(val);
	}
}

static Value ExpContentValue(const ExpBindData &bind, yyjson_val *item, column_t col) {
	auto location = ExpGet(item, "location");
	switch (col) {
	case COL_ID:
		return ExpBigint(ExpGet(item, "id"));
	case COL_REMOTE_ID:
		return ExpVarchar(ExpGet(item, "remoteId"));
	case COL_CLASS_IDENTIFIER:
		return ExpVarchar(ExpGet(item, "classIdentifier"));
	case COL_CLASS_NAME:
		return ExpVarchar(ExpGet(item, "className"));
	case COL_NAME:
		return ExpVarchar(ExpGet(item, "name"));
	case COL_LANGUAGE:
		return ExpVarchar(ExpGet(item, "language"));
	case COL_LANGUAGES: {
		auto languages = ExpGet(item, "languages");
		vector<Value> values;
		if (languages && yyjson_is_arr(languages)) {
			size_t idx, max;
			yyjson_val *language;
			yyjson_arr_foreach(languages, idx, max, language) {
				values.push_back(ExpVarchar(language));
			}
		}
		return Value::LIST(LogicalType::VARCHAR, std::move(values));
	}
	case COL_MAIN_LANGUAGE:
		return ExpVarchar(ExpGet(item, "mainLanguage"));
	case COL_PUBLISHED:
		return ExpTimestamp(ExpGet(item, "published"));
	case COL_MODIFIED:
		return ExpTimestamp(ExpGet(item, "modified"));
	case COL_OWNER_ID:
		return ExpBigint(ExpGet(item, "ownerId"));
	case COL_SECTION_ID:
		return ExpBigint(ExpGet(item, "sectionId"));
	case COL_MAIN_LOCATION_ID:
		return ExpBigint(ExpGet(item, "mainLocationId"));
	case COL_LOCATION_ID:
		return ExpBigint(ExpGet(location, "id"));
	case COL_PARENT_LOCATION_ID:
		return ExpBigint(ExpGet(location, "parentId"));
	case COL_DEPTH:
		return ExpInteger(ExpGet(location, "depth"));
	case COL_PATH_STRING:
		return ExpVarchar(ExpGet(location, "pathString"));
	case COL_PRIORITY:
		return ExpInteger(ExpGet(location, "priority"));
	case COL_HIDDEN:
		return ExpBoolean(ExpGet(location, "hidden"));
	case COL_INVISIBLE:
		return ExpBoolean(ExpGet(location, "invisible"));
	case COL_URL_ALIAS:
		return ExpVarchar(ExpGet(location, "urlAlias"));
	case COL_URL:
		return ExpVarchar(ExpGet(item, "url"));
	case COL_HREF:
		return ExpVarchar(ExpGet(item, "href"));
	case COL_FIELDS:
		return ExpJsonValue(ExpGet(item, "fields"));
	default:
		break;
	}
	if (col >= COL_COUNT && col < COL_COUNT + bind.flat_fields.size()) {
		auto &field = bind.flat_fields[col - COL_COUNT];
		return ExpFlatValue(ExpGet(ExpGet(item, "fields"), field.identifier.c_str()), field.type);
	}
	return Value();
}

static Value ExpClassValue(yyjson_val *item, column_t col) {
	switch (col) {
	case 0:
		return ExpVarchar(ExpGet(item, "identifier"));
	case 1:
		return ExpVarchar(ExpGet(item, "name"));
	case 2:
		return ExpVarchar(ExpGet(item, "description"));
	case 3:
		return ExpBoolean(ExpGet(item, "container"));
	case 4: {
		auto fields = ExpGet(item, "fields");
		return Value::INTEGER(fields && yyjson_is_arr(fields) ? static_cast<int32_t>(yyjson_arr_size(fields)) : 0);
	}
	case 5: {
		auto fields = ExpGet(item, "fields");
		vector<Value> values;
		auto struct_type = ExpClassFieldType();
		if (fields && yyjson_is_arr(fields)) {
			size_t idx, max;
			yyjson_val *field;
			yyjson_arr_foreach(fields, idx, max, field) {
				vector<Value> parts;
				parts.push_back(ExpVarchar(ExpGet(field, "identifier")));
				parts.push_back(ExpVarchar(ExpGet(field, "name")));
				parts.push_back(ExpVarchar(ExpGet(field, "datatype")));
				parts.push_back(ExpBoolean(ExpGet(field, "required")));
				parts.push_back(ExpBoolean(ExpGet(field, "translatable")));
				parts.push_back(ExpBoolean(ExpGet(field, "searchable")));
				values.push_back(Value::STRUCT(struct_type, std::move(parts)));
			}
		}
		return Value::LIST(struct_type, std::move(values));
	}
	case 6:
		return ExpVarchar(ExpGet(item, "itemsHref"));
	default:
		return Value();
	}
}

static bool ExpBelowModifiedBound(const ExpBindData &bind, yyjson_val *item) {
	if (!bind.has_modified_bound) {
		return false;
	}
	int64_t micros;
	auto modified = ExpGet(item, "modified");
	if (!modified || !yyjson_is_str(modified) || !ExpParseIsoMicros(ExpStr(modified), micros)) {
		return false;
	}
	return bind.modified_bound_strict ? micros <= bind.modified_bound : micros < bind.modified_bound;
}

static void ExpScan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &bind = data.bind_data->Cast<ExpBindData>();
	auto &state = data.global_state->Cast<ExpGlobalState>();
	idx_t count = 0;
	while (count < STANDARD_VECTOR_SIZE) {
		if (bind.max_rows >= 0 && state.rows_emitted >= bind.max_rows) {
			break;
		}
		if (state.item_index >= state.item_count) {
			if (!ExpFetchPage(context, bind, state)) {
				break;
			}
			continue;
		}
		auto item = ExpCurrentItem(state);
		state.item_index++;
		if (!item) {
			continue;
		}
		if (ExpBelowModifiedBound(bind, item)) {
			// Sorted by MODIFIED DESC: everything after this item is older still.
			state.item_index = state.item_count;
			state.finished = true;
			state.next_cursor.clear();
			break;
		}
		for (idx_t i = 0; i < output.ColumnCount(); i++) {
			auto col = i < state.column_ids.size() ? state.column_ids[i] : column_t(i);
			output.data[i].Append(bind.op == ExpOp::CLASSES ? ExpClassValue(item, col)
			                                                : ExpContentValue(bind, item, col));
		}
		count++;
		state.rows_emitted++;
	}
	output.SetCardinalityUnsafe(count);
}

//===--------------------------------------------------------------------===//
// Secret
//===--------------------------------------------------------------------===//

static unique_ptr<BaseSecret> ExpCreateSecret(ClientContext &context, CreateSecretInput &input) {
	auto scope = input.scope;
	string token;
	for (auto &option : input.options) {
		auto key = StringUtil::Lower(option.first);
		if (key == "token" || key == "api_key") {
			token = option.second.ToString();
		} else if (key == "base_url") {
			if (scope.empty()) {
				auto base = option.second.ToString();
				while (!base.empty() && base.back() == '/') {
					base.pop_back();
				}
				scope.push_back(base);
			}
		} else {
			throw InvalidInputException("exponentialcms: unknown parameter '%s' for a secret of type exponential",
			                            option.first);
		}
	}
	if (token.empty()) {
		throw InvalidInputException("exponentialcms: a secret of type exponential needs TOKEN (or API_KEY)");
	}
	if (scope.empty()) {
		scope.push_back("http://");
		scope.push_back("https://");
	}
	auto secret = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);
	secret->secret_map["token"] = Value(token);
	secret->redact_keys = {"token"};
	return std::move(secret);
}

//===--------------------------------------------------------------------===//
// Registration
//===--------------------------------------------------------------------===//

//! A keyword-only parameter (name := value), NULL when the call leaves it out.
static void ExpKeyword(TableFunction &function, const char *name, const LogicalType &type) {
	function.GetSignature().AddKeywordOnly(Identifier(name), type, Value(type));
}

static void ExpSetContentNamedParameters(TableFunction &function, bool children) {
	ExpKeyword(function, "lang", LogicalType::VARCHAR);
	ExpKeyword(function, "image_aliases", LogicalType::VARCHAR);
	ExpKeyword(function, "flatten", LogicalType::BOOLEAN);
	ExpKeyword(function, "class", LogicalType::VARCHAR);
	ExpKeyword(function, "page_size", LogicalType::BIGINT);
	ExpKeyword(function, "max_rows", LogicalType::BIGINT);
	if (children) {
		ExpKeyword(function, "depth", LogicalType::BIGINT);
		ExpKeyword(function, "sort", LogicalType::VARCHAR);
		ExpKeyword(function, "direction", LogicalType::VARCHAR);
	} else {
		ExpKeyword(function, "parent", LogicalType::BIGINT);
	}
}

static TableFunction ExpMakeFunction(const char *name, vector<LogicalType> arguments, table_function_bind_t bind) {
	TableFunction function(Identifier(name), arguments, ExpScan, bind, ExpInitGlobal);
	function.projection_pushdown = true;
	return function;
}

static void LoadInternal(ExtensionLoader &loader) {
	// exp_children(base_url, location_id [, depth])
	TableFunctionSet children_set(Identifier("exp_children"));
	for (idx_t with_depth = 0; with_depth < 2; with_depth++) {
		vector<LogicalType> arguments {LogicalType::VARCHAR, LogicalType::BIGINT};
		if (with_depth) {
			arguments.push_back(LogicalType::BIGINT);
		}
		auto function = ExpMakeFunction("exp_children", arguments, ExpChildrenBind);
		function.pushdown_complex_filter = ExpPushdownComplexFilter;
		ExpSetContentNamedParameters(function, true);
		children_set.AddFunction(function);
	}
	loader.RegisterFunction(children_set);

	auto search = ExpMakeFunction("exp_search", {LogicalType::VARCHAR, LogicalType::VARCHAR}, ExpSearchBind);
	search.pushdown_complex_filter = ExpPushdownComplexFilter;
	ExpSetContentNamedParameters(search, false);
	loader.RegisterFunction(search);

	auto content = ExpMakeFunction("exp_content", {LogicalType::VARCHAR, LogicalType::BIGINT}, ExpContentBind);
	ExpKeyword(content, "lang", LogicalType::VARCHAR);
	ExpKeyword(content, "image_aliases", LogicalType::VARCHAR);
	ExpKeyword(content, "flatten", LogicalType::BOOLEAN);
	loader.RegisterFunction(content);

	auto resolve = ExpMakeFunction("exp_resolve", {LogicalType::VARCHAR, LogicalType::VARCHAR}, ExpResolveBind);
	ExpKeyword(resolve, "lang", LogicalType::VARCHAR);
	ExpKeyword(resolve, "image_aliases", LogicalType::VARCHAR);
	ExpKeyword(resolve, "flatten", LogicalType::BOOLEAN);
	loader.RegisterFunction(resolve);

	auto classes = ExpMakeFunction("exp_classes", {LogicalType::VARCHAR}, ExpClassesBind);
	loader.RegisterFunction(classes);

	SecretType secret_type;
	secret_type.name = Identifier("exponential");
	secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	secret_type.default_provider = "config";
	secret_type.extension = "exponentialcms";
	loader.RegisterSecretType(secret_type);

	CreateSecretFunction secret_function = {"exponential", "config", ExpCreateSecret};
	secret_function.named_parameters["token"] = LogicalType::VARCHAR;
	secret_function.named_parameters["api_key"] = LogicalType::VARCHAR;
	secret_function.named_parameters["base_url"] = LogicalType::VARCHAR;
	loader.RegisterFunction(secret_function);
}

void ExponentialcmsExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string ExponentialcmsExtension::Name() {
	return "exponentialcms";
}

std::string ExponentialcmsExtension::Version() const {
	return EXT_VERSION_EXPONENTIALCMS;
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(exponentialcms, loader) {
	duckdb::LoadInternal(loader);
}
}
