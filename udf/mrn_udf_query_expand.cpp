/* -*- c-basic-offset: 2; indent-tabs-mode: nil -*- */
/*
  Copyright (C) 2017-2026  Sutou Kouhei <kou@clear-code.com>

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
  Lesser General Public License for more details.

  You should have received a copy of the GNU Lesser General Public
  License along with this library; if not, write to the Free Software
  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
*/

#include <mrn.hpp>
#include <mrn_mysql.h>
#include <mrn_mysql_compat.h>
#include <mrn_path_mapper.hpp>
#include <mrn_windows.hpp>
#include <mrn_macro.hpp>
#include <mrn_variables.hpp>
#include <mrn_database_manager.hpp>
#include <mrn_context_pool.hpp>
#include <mrn_current_thread.hpp>
#include <mrn_query_parser.hpp>
#include <mrn_smart_grn_obj.hpp>

#include <sql_table.h>
#ifdef MRN_MARIADB_P
#  include <sql_parse.h>
#else
#  include <auth/auth_common.h>
#  include <dd/cache/dictionary_client.h>
#  include <dd/dd_table.h>
#endif

#include <set>
#include <string>

extern mrn::DatabaseManager* mrn_db_manager;
extern mrn::ContextPool* mrn_context_pool;

namespace mrn {
  struct QueryExpandInfo {
    grn_ctx* ctx;
    grn_obj expanded_query;
    grn_obj* term_column;
    grn_obj* expanded_term_column;
  };

  // mroonga_query_expand() reads Groonga objects directly. We need to
  // check MySQL/MariaDB privileges for Groonga objects that are
  // created for MySQL/MariaDB tables by ourselves.
  //
  // We don't check privileges for Groonga objects that aren't related
  // to MySQL/MariaDB tables such as Groonga tables created by
  // mroonga_command(). They aren't protected by MySQL/MariaDB
  // privileges.
  class QueryExpandPrivilegeChecker {
  public:
    QueryExpandPrivilegeChecker(grn_ctx* ctx,
                                THD* thd,
                                const char* db_name,
                                char* message)
        : ctx_(ctx),
          thd_(thd),
          db_name_(db_name),
          message_(message),
          tables_(),
          mysql_table_names_(),
          internal_table_names_(),
          accept_nonexistent_mysql_table_(true)
    {
    }

    // By default, we accept a nonexistent MySQL/MariaDB table without
    // privileges because its Groonga table is a Groonga only table
    // such as a table created by mroonga_command(). This is for the
    // case that the Groonga table doesn't exist too.
    void deny_nonexistent_mysql_table()
    {
      accept_nonexistent_mysql_table_ = false;
    }

    // Collects a MySQL/MariaDB table for the given Groonga table
    // name. This doesn't require that the Groonga table exists. This
    // is for checking privileges before we report whether the given
    // object exists or not.
    void add_table_name(const char* name, size_t name_length)
    {
      collect_mysql_table_name(name, name_length);
    }

    // Collects tables that are referred by the given column name. If
    // the given column name is "a.b.c", tables of "a"/"a.b"/"a.b.c"
    // are collected too.
    void add_column(grn_obj* table, const char* name, size_t name_length)
    {
      add_table(table);
      // This keeps the current range. We need to unlink it to
      // decrement its reference count when reference count is
      // enabled.
      mrn::SmartGrnObj range(ctx_, static_cast<grn_obj*>(nullptr));
      auto current_table = table;
      auto current = name;
      auto end = name + name_length;
      while (current_table && current < end) {
        auto separator =
          static_cast<const char*>(memchr(current, '.', end - current));
        auto part_end = separator ? separator : end;
        auto column = grn_obj_column(ctx_,
                                     current_table,
                                     current,
                                     static_cast<uint>(part_end - current));
        if (!column) {
          break;
        }
        auto range_id = grn_obj_get_range(ctx_, column);
        grn_obj_unlink(ctx_, column);
        range.reset(grn_ctx_at(ctx_, range_id));
        if (range.get() && grn_obj_is_table(ctx_, range.get())) {
          add_table(range.get());
          current_table = range.get();
        } else {
          current_table = nullptr;
        }
        if (!separator) {
          break;
        }
        current = separator + 1;
      }
    }

    bool check()
    {
      for (const auto& table_name : tables_) {
        collect_mysql_table_name(table_name.data(), table_name.size());
        collect_mysql_table_names_from_sources(table_name);
      }
      // We check privileges before we report internal tables. If we
      // don't do this, a user who doesn't have privileges can know
      // internal table names related to tables that the user can't
      // read.
      for (const auto& mysql_table_name : mysql_table_names_) {
        if (!check_mysql_table(mysql_table_name)) {
          return false;
        }
      }
      if (!internal_table_names_.empty()) {
        const auto& internal_table_name = *(internal_table_names_.begin());
        snprintf(message_,
                 MYSQL_ERRMSG_SIZE,
                 "mroonga_query_expand(): "
                 "internal table can't be used: <%s>",
                 internal_table_name.c_str());
        return false;
      }
      return true;
    }

  private:
    grn_ctx* ctx_;
    THD* thd_;
    const char* db_name_;
    char* message_;
    std::set<std::string> tables_;
    std::set<std::string> mysql_table_names_;
    std::set<std::string> internal_table_names_;
    bool accept_nonexistent_mysql_table_;

    void add_table(grn_obj* table)
    {
      char name[GRN_TABLE_MAX_KEY_SIZE];
      auto name_length = grn_obj_name(ctx_, table, name, sizeof(name));
      if (name_length <= 0) {
        return;
      }
      tables_.emplace(name, name_length);
    }

    // A lexicon may have a custom name. For example, "table" index
    // parameter can specify a custom lexicon name. A lexicon has
    // tokens of source columns. So we need to check privileges of
    // tables that have source columns.
    void collect_mysql_table_names_from_sources(const std::string& table_name)
    {
      mrn::SmartGrnObj table(ctx_,
                             table_name.data(),
                             static_cast<int>(table_name.size()));
      if (!table.get()) {
        return;
      }
      auto columns = grn_hash_create(ctx_,
                                     nullptr,
                                     sizeof(grn_id),
                                     0,
                                     GRN_OBJ_TABLE_HASH_KEY | GRN_HASH_TINY);
      if (!columns) {
        return;
      }
      grn_table_columns(ctx_,
                        table.get(),
                        "",
                        0,
                        reinterpret_cast<grn_obj*>(columns));
      grn_obj source_ids;
      GRN_RECORD_INIT(&source_ids, GRN_OBJ_VECTOR, GRN_ID_NIL);
      GRN_HASH_EACH_BEGIN(ctx_, columns, cursor, id)
      {
        void* key;
        grn_hash_cursor_get_key(ctx_, cursor, &key);
        auto column_id = *static_cast<grn_id*>(key);
        mrn::SmartGrnObj column(ctx_, column_id);
        if (!column.get()) {
          continue;
        }
        if (!grn_obj_is_index_column(ctx_, column.get())) {
          continue;
        }
        GRN_BULK_REWIND(&source_ids);
        grn_obj_get_info(ctx_, column.get(), GRN_INFO_SOURCE, &source_ids);
        auto n_sources = GRN_RECORD_VECTOR_SIZE(&source_ids);
        for (size_t i = 0; i < n_sources; ++i) {
          auto source_id = GRN_RECORD_VALUE_AT(&source_ids, i);
          mrn::SmartGrnObj source(ctx_, source_id);
          if (!source.get()) {
            continue;
          }
          mrn::SmartGrnObj source_column_table(ctx_,
                                               static_cast<grn_obj*>(nullptr));
          auto source_table = source.get();
          if (!grn_obj_is_table(ctx_, source_table)) {
            source_column_table.reset(grn_column_table(ctx_, source_table));
            source_table = source_column_table.get();
          }
          if (!source_table) {
            continue;
          }
          char name[GRN_TABLE_MAX_KEY_SIZE];
          auto name_length =
            grn_obj_name(ctx_, source_table, name, sizeof(name));
          if (name_length > 0) {
            collect_mysql_table_name(name, name_length);
          }
        }
      }
      GRN_HASH_EACH_END(ctx_, cursor);
      GRN_OBJ_FIN(ctx_, &source_ids);
      grn_hash_close(ctx_, columns);
    }

    // Groonga table names for MySQL/MariaDB tables:
    //
    //   * "${encoded_table_name}": Table
    //   * "${encoded_table_name}#${encoded_index_name}": Lexicon
    //   * "${encoded_table_name}-${index_name}": Lexicon (old)
    //
    // TODO: Mroonga doesn't support partitioning for now. If we
    // support it, we need to confirm that this works with
    // "${encoded_table_name}#P#${partition}" for partitions and add
    // tests for it.
    //
    // "#" and "-" aren't used in encoded MySQL/MariaDB table names.
    // "." isn't used in them too. We also stop at "." for a column
    // name such as "${encoded_table_name}.${column}" that is given
    // to add_table_name().
    //
    // A name that starts with "#sql" is an internal name such as
    // "#sql-..." for a temporary table used by ALTER TABLE. It may
    // have data of a MySQL/MariaDB table but we can't find the
    // MySQL/MariaDB table from its name. So we reject it.
    //
    // Other names that start with "#" or "-" aren't related to
    // MySQL/MariaDB tables because encoded MySQL/MariaDB table names
    // don't start with them. They are Groonga only tables such as
    // tables created by mroonga_command().
    void collect_mysql_table_name(const char* name, size_t name_length)
    {
      size_t encoded_table_name_length = 0;
      for (; encoded_table_name_length < name_length;
           ++encoded_table_name_length) {
        auto c = name[encoded_table_name_length];
        if (c == '#' || c == '-' || c == '.') {
          break;
        }
      }
      if (encoded_table_name_length == 0) {
        static const char internal_prefix[] = "#sql";
        static const size_t internal_prefix_length =
          sizeof(internal_prefix) - 1;
        if (name_length >= internal_prefix_length &&
            memcmp(name, internal_prefix, internal_prefix_length) == 0) {
          internal_table_names_.emplace(name, name_length);
        }
        return;
      }
      char encoded_table_name[FN_REFLEN + 1];
      if (encoded_table_name_length >= sizeof(encoded_table_name)) {
        // This can't be a MySQL/MariaDB table name because it's too
        // long. But we reject it instead of treating it as a Groonga
        // only table because we can't check privileges for it.
        internal_table_names_.emplace(name, name_length);
        return;
      }
      memcpy(encoded_table_name, name, encoded_table_name_length);
      encoded_table_name[encoded_table_name_length] = '\0';
      char mysql_table_name[FN_REFLEN + 1];
      auto mysql_table_name_length =
        filename_to_tablename(encoded_table_name,
                              mysql_table_name,
                              sizeof(mysql_table_name),
                              true);
      mysql_table_names_.emplace(mysql_table_name, mysql_table_name_length);
    }

    bool check_mysql_table(const std::string& mysql_table_name)
    {
#ifdef NO_EMBEDDED_ACCESS_CHECKS
      return true;
#else
      // We can't pass db_name_ directly because
      // MRN_DECLARE_TABLE_LIST() uses db_name_ internally.
      auto db_name = db_name_;
      MRN_DECLARE_TABLE_LIST(table_list,
                             db_name,
                             strlen(db_name),
                             mysql_table_name.c_str(),
                             mysql_table_name.size(),
                             mysql_table_name.c_str(),
                             TL_READ);
      // check_table_access() also accepts column level privileges. We
      // don't check column level privileges. So we require table level
      // (or wider level) SELECT privilege.
      if (!check_table_access(thd_, SELECT_ACL, &table_list, false, 1, true) &&
          ((table_list.grant.privilege & SELECT_ACL) == SELECT_ACL)) {
        return true;
      }

      if (accept_nonexistent_mysql_table_) {
        bool exists;
        if (!mysql_table_exists(mysql_table_name, &exists)) {
          return false;
        }
        if (!exists) {
          // This isn't a Groonga object for MySQL/MariaDB table.
          return true;
        }
      }

      snprintf(message_,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): "
               "SELECT command denied: <%s>.<%s>",
               db_name_,
               mysql_table_name.c_str());
      return false;
#endif
    }

    bool mysql_table_exists(const std::string& mysql_table_name, bool* exists)
    {
#ifdef MRN_MARIADB_P
      LEX_CSTRING db_name = {db_name_, strlen(db_name_)};
      LEX_CSTRING table_name = {mysql_table_name.c_str(),
                                mysql_table_name.size()};
      *exists = MRN_HA_TABLE_EXISTS(thd_, &db_name, &table_name);
      return true;
#else
      MDL_request mdl_request;
      MDL_REQUEST_INIT(&mdl_request,
                       MDL_key::TABLE,
                       db_name_,
                       mysql_table_name.c_str(),
                       MDL_SHARED,
                       MDL_EXPLICIT);
      // We don't wait for the lock. If we can't acquire the lock
      // immediately, the table is used by others. It means that the
      // table exists.
      if (thd_->mdl_context.try_acquire_lock(&mdl_request)) {
        auto error_message = take_error_message();
        snprintf(message_,
                 MYSQL_ERRMSG_SIZE,
                 "mroonga_query_expand(): failed to lock table: <%s>.<%s>: %s",
                 db_name_,
                 mysql_table_name.c_str(),
                 error_message.c_str());
        return false;
      }
      if (!mdl_request.ticket) {
        *exists = true;
        return true;
      }
      auto failed = dd::table_exists(thd_->dd_client(),
                                     db_name_,
                                     mysql_table_name.c_str(),
                                     exists);
      thd_->mdl_context.release_lock(mdl_request.ticket);
      if (failed) {
        auto error_message = take_error_message();
        snprintf(message_,
                 MYSQL_ERRMSG_SIZE,
                 "mroonga_query_expand(): "
                 "failed to check table existence: <%s>.<%s>: %s",
                 db_name_,
                 mysql_table_name.c_str(),
                 error_message.c_str());
        return false;
      }
      return true;
#endif
    }

#ifndef MRN_MARIADB_P
    // We need to clear the error in the diagnostics area because
    // the caller reports an error by ER_CANT_INITIALIZE_UDF with our
    // message. This returns the cleared error message to include it
    // in our message.
    std::string take_error_message()
    {
      std::string error_message;
      if (thd_->is_error()) {
        error_message = thd_->get_stmt_da()->message_text();
      }
      thd_->clear_error();
      return error_message;
    }
#endif
  };
} // namespace mrn

MRN_BEGIN_DECLS

static void mrn_query_expand_info_free(mrn::QueryExpandInfo* info)
{
  MRN_DBUG_ENTER_FUNCTION();

  if (!info) {
    DBUG_VOID_RETURN;
  }

  if (info->ctx) {
    GRN_OBJ_FIN(info->ctx, &(info->expanded_query));
    if (grn_obj_is_accessor(info->ctx, info->expanded_term_column)) {
      grn_obj_unlink(info->ctx, info->expanded_term_column);
    }
    if (grn_obj_is_accessor(info->ctx, info->term_column)) {
      grn_obj_unlink(info->ctx, info->term_column);
    }
    mrn_context_pool->release(info->ctx);
  }
  my_free(info);

  DBUG_VOID_RETURN;
}

MRN_API mrn_bool mroonga_query_expand_init(UDF_INIT* init,
                                           UDF_ARGS* args,
                                           char* message)
{
  mrn::QueryExpandInfo* info = NULL;

  MRN_DBUG_ENTER_FUNCTION();

  init->ptr = NULL;

  if (!mrn_initialized) {
    snprintf(message,
             MYSQL_ERRMSG_SIZE,
             "mroonga_query_expand(): Mroonga isn't initialized");
    goto error;
  }

  if (args->arg_count != 4) {
    sprintf(message,
            "mroonga_query_expand(): wrong number of arguments: %u for 4",
            args->arg_count);
    goto error;
  }
  if (args->arg_type[0] != STRING_RESULT) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 1st argument must be table name as string");
    goto error;
  }
  if (args->arg_type[1] != STRING_RESULT) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 2nd argument must be term column name as string");
    goto error;
  }
  if (args->arg_type[2] != STRING_RESULT) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 3rd argument must be expanded term column name as string");
    goto error;
  }
  if (args->arg_type[3] != STRING_RESULT) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 4th argument must be query as string");
    goto error;
  }

  // We use the 1st-3rd arguments in mroonga_query_expand_init(). So
  // they must be non-NULL constant. args->args[N] is NULL for a
  // non-constant argument and NULL.
  if (!args->args[0]) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 1st argument must be a non-NULL constant");
    goto error;
  }
  if (!args->args[1]) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 2nd argument must be a non-NULL constant");
    goto error;
  }
  if (!args->args[2]) {
    strcpy(message,
           "mroonga_query_expand(): "
           "the 3rd argument must be a non-NULL constant");
    goto error;
  }

  init->maybe_null = 1;

  info = static_cast<mrn::QueryExpandInfo*>(
    mrn_my_malloc(sizeof(mrn::QueryExpandInfo), MYF(MY_WME | MY_ZEROFILL)));
  if (!info) {
    snprintf(message,
             MYSQL_ERRMSG_SIZE,
             "mroonga_query_expand(): failed to allocate memory");
    goto error;
  }

  {
    const char* current_db_path = MRN_THD_DB_PATH(current_thd);
    if (!current_db_path) {
      snprintf(message,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): no current database");
      goto error;
    }

    mrn::Database* db;
    int error = mrn_db_manager->open(current_db_path, &db);
    if (error != 0) {
      snprintf(message,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): failed to open database: %s",
               mrn_db_manager->error_message());
      goto error;
    }
    info->ctx = mrn_context_pool->pull();
    grn_ctx_use(info->ctx, db->get());
  }

  GRN_TEXT_INIT(&(info->expanded_query), 0);

  {
    const char* table_name = args->args[0];
    unsigned int table_name_length = args->lengths[0];
    const char* term_column_name = args->args[1];
    unsigned int term_column_name_length = args->lengths[1];
    const char* expanded_term_column_name = args->args[2];
    unsigned int expanded_term_column_name_length = args->lengths[2];
    grn_obj* table = grn_ctx_get(info->ctx, table_name, table_name_length);
    // We check privileges before we report whether the table and
    // columns exist or not. If we don't do this, a user who doesn't
    // have privileges can know whether a table/column exists or not
    // by error messages.
    {
      mrn::QueryExpandPrivilegeChecker checker(info->ctx,
                                               current_thd,
                                               MRN_THD_DB_PATH(current_thd),
                                               message);
      checker.add_table_name(table_name, table_name_length);
      if (!table) {
        // If we accept a nonexistent MySQL/MariaDB table here, a
        // user who doesn't have privileges can know whether a
        // MySQL/MariaDB table exists or not by comparing "SELECT
        // command denied" and "table doesn't exist".
        checker.deny_nonexistent_mysql_table();
      } else if (grn_obj_is_table(info->ctx, table)) {
        // This also checks tables referred by "reference.column"
        // before we report whether "column" exists or not.
        checker.add_column(table, term_column_name, term_column_name_length);
        checker.add_column(table,
                           expanded_term_column_name,
                           expanded_term_column_name_length);
      }
      if (!checker.check()) {
        goto error;
      }
    }
    if (!table) {
      snprintf(message,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): table doesn't exist: <%.*s>",
               static_cast<int>(table_name_length),
               table_name);
      goto error;
    }
    // QueryExpandPrivilegeChecker assumes that this is a table. If
    // this is a column such as "table.column", its name can't be
    // mapped to a MySQL/MariaDB table name.
    if (!grn_obj_is_table(info->ctx, table)) {
      snprintf(message,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): not a table: <%.*s>",
               static_cast<int>(table_name_length),
               table_name);
      goto error;
    }

    info->term_column = grn_obj_column(info->ctx,
                                       table,
                                       term_column_name,
                                       term_column_name_length);
    if (!info->term_column) {
      snprintf(message,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): term column doesn't exist: <%.*s.%.*s>",
               static_cast<int>(table_name_length),
               table_name,
               static_cast<int>(term_column_name_length),
               term_column_name);
      goto error;
    }

    info->expanded_term_column =
      grn_obj_column(info->ctx,
                     table,
                     expanded_term_column_name,
                     expanded_term_column_name_length);
    if (!info->expanded_term_column) {
      snprintf(message,
               MYSQL_ERRMSG_SIZE,
               "mroonga_query_expand(): "
               "expanded term column doesn't exist: <%.*s.%.*s>",
               static_cast<int>(table_name_length),
               table_name,
               static_cast<int>(expanded_term_column_name_length),
               expanded_term_column_name);
      goto error;
    }
  }

  init->ptr = reinterpret_cast<char*>(info);

  DBUG_RETURN(false);

error:
  mrn_query_expand_info_free(info);
  DBUG_RETURN(true);
}

static void query_expand(mrn::QueryExpandInfo* info, UDF_ARGS* args)
{
  grn_ctx* ctx = info->ctx;
  const char* query = args->args[3];
  unsigned int query_length = args->lengths[3];

  mrn::QueryParser query_parser(info->ctx, current_thd, NULL, NULL, 0, NULL);
  const char* raw_query;
  size_t raw_query_length;
  grn_operator default_operator;
  grn_expr_flags flags;
  query_parser.parse_pragma(query,
                            query_length,
                            &raw_query,
                            &raw_query_length,
                            &default_operator,
                            &flags);
  GRN_TEXT_SET(info->ctx, &(info->expanded_query), query, raw_query - query);
  grn_expr_syntax_expand_query_by_table(ctx,
                                        raw_query,
                                        static_cast<int>(raw_query_length),
                                        flags,
                                        info->term_column,
                                        info->expanded_term_column,
                                        &(info->expanded_query));
}

MRN_API char* mroonga_query_expand(UDF_INIT* init,
                                   UDF_ARGS* args,
                                   char* result,
                                   unsigned long* length,
                                   uchar* is_null,
                                   uchar* error)
{
  MRN_DBUG_ENTER_FUNCTION();

  mrn::QueryExpandInfo* info =
    reinterpret_cast<mrn::QueryExpandInfo*>(init->ptr);
  grn_ctx* ctx = info->ctx;

  if (!args->args[3]) {
    *is_null = 1;
    DBUG_RETURN(NULL);
  }

  *is_null = 0;

  query_expand(info, args);

  if (ctx->rc) {
    char message[MYSQL_ERRMSG_SIZE];
    snprintf(message,
             MYSQL_ERRMSG_SIZE,
             "mroonga_query_expand(): "
             "failed to expand: %s",
             ctx->errbuf);
    my_message(ER_ERROR_ON_WRITE, message, MYF(0));
    goto error;
  }

  *length = static_cast<unsigned long>(GRN_TEXT_LEN(&(info->expanded_query)));
  DBUG_RETURN(GRN_TEXT_VALUE(&(info->expanded_query)));

error:
  *error = 1;
  DBUG_RETURN(NULL);
}

MRN_API void mroonga_query_expand_deinit(UDF_INIT* init)
{
  MRN_DBUG_ENTER_FUNCTION();
  mrn::QueryExpandInfo* info =
    reinterpret_cast<mrn::QueryExpandInfo*>(init->ptr);
  mrn_query_expand_info_free(info);
  DBUG_VOID_RETURN;
}

MRN_END_DECLS
