#pragma once
#include <cstdint>
#include <string>

#include <ruvia/db_entity.h>

namespace ultraterimal::server {
RUVIA_DB_ENTITY(
    DeviceEntity,
    "devices",
    RUVIA_DB_COLUMN(id, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .primary_key_ = true, .length_ = 128}),
    RUVIA_DB_COLUMN(name, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .length_ = 128}),
    RUVIA_DB_COLUMN(credential_hash, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .length_ = 64}),
    RUVIA_DB_COLUMN(owner_id, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .nullable_ = true, .length_ = 128}),
    RUVIA_DB_COLUMN(enrolled, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"TRUE"}}),
    RUVIA_DB_COLUMN(platform, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .length_ = 32, .default_expression_ = ruvia::fixed_string{"'windows-x64'"}}),
    RUVIA_DB_COLUMN(agent_version, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .nullable_ = true, .length_ = 64}),
    RUVIA_DB_COLUMN(revoked_at, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::timestamp, .nullable_ = true}),
    RUVIA_DB_COLUMN(last_seen_at, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::timestamp, .nullable_ = true}),
    RUVIA_DB_COLUMN(created_at, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::timestamp, .default_expression_ = ruvia::fixed_string{"UTC_TIMESTAMP(6)"}}));

RUVIA_DB_ENTITY(
    DeviceGrantEntity,
    "device_grants",
    RUVIA_DB_COLUMN(device_id, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .primary_key_ = true, .length_ = 128}),
    RUVIA_DB_COLUMN(user_id, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .primary_key_ = true, .length_ = 128}),
    RUVIA_DB_COLUMN(desktop, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"TRUE"}}),
    RUVIA_DB_COLUMN(vnc, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"TRUE"}}),
    RUVIA_DB_COLUMN(ssh, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"TRUE"}}),
    RUVIA_DB_COLUMN(write_control, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"TRUE"}}),
    RUVIA_DB_COLUMN(system_restart, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"FALSE"}}),
    RUVIA_DB_COLUMN(manage_credentials, bool, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::boolean, .default_expression_ = ruvia::fixed_string{"FALSE"}}),
    RUVIA_DB_COLUMN(verification_method, std::string, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::varchar, .length_ = 16, .default_expression_ = ruvia::fixed_string{"'direct'"}}),
    RUVIA_DB_COLUMN(revision, std::int64_t, ruvia::db_column_options{.data_type_ = ruvia::db_data_type::big_int}));
} // namespace ultraterimal::server
