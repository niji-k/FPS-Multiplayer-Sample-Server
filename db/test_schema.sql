-- Test database for tools/testclient (task S14). Same table as db/schema.sql; keep them identical.
-- The test suites register throwaway accounts here (server started with --db-name fps_test).
-- Empty it any time: TRUNCATE TABLE fps_test.accounts;
-- Safe to run again: it never drops or changes existing data.
--
-- Run once:
--   mysql -u root -p < db/test_schema.sql

CREATE DATABASE IF NOT EXISTS fps_test
  CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci;
USE fps_test;

CREATE TABLE IF NOT EXISTS accounts (
  -- Surrogate key (D20): small secondary indexes and references; the login ID stays out of other tables.
  account_id    INT UNSIGNED NOT NULL AUTO_INCREMENT,
  -- Login ID (A72): 4-16 of a-z 0-9 _, lowercased by the server. ASCII, case-insensitive unique.
  login_id      VARCHAR(16) CHARACTER SET ascii COLLATE ascii_general_ci NOT NULL,
  -- Nickname (A72): 1-16 bytes of UTF-8. Unique ignoring case, but accents count (as_ci).
  nickname      VARCHAR(16) CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_as_ci NOT NULL,
  -- PBKDF2-HMAC-SHA256 (A73): 32-byte hash, 16-byte random salt, iterations per row.
  pw_hash       BINARY(32)   NOT NULL,
  pw_salt       BINARY(16)   NOT NULL,
  pw_iterations INT UNSIGNED NOT NULL,
  created_at    DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP,
  last_login_at DATETIME     NULL DEFAULT NULL,
  PRIMARY KEY (account_id),
  UNIQUE KEY uq_login_id (login_id),
  UNIQUE KEY uq_nickname (nickname)
) ENGINE = InnoDB DEFAULT CHARSET = utf8mb4 COLLATE = utf8mb4_0900_ai_ci;
