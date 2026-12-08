-- clank schema: accounts (task S13, decisions D20, D22, A72, A73) and rankings (task S18,
-- decisions D4, A77). MySQL 8.0.
-- Safe to run again: it never drops or changes existing data.
--
-- Run once (prompts for the password):
--   mysql -u root -p < db/schema.sql
-- The server needs only SELECT, INSERT and UPDATE on fps.accounts and fps.rankings.
-- The test client uses a separate database, fps_test: db/test_schema.sql (same tables).
-- Keep the CREATE TABLE statements in both files identical. Run both again after a new
-- table is added (CREATE TABLE IF NOT EXISTS leaves existing tables and rows alone).

CREATE DATABASE IF NOT EXISTS fps
  CHARACTER SET utf8mb4 COLLATE utf8mb4_0900_ai_ci;
USE fps;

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

-- Ranking (task S18, decisions D4, A76, A77): lifetime score per account. A row appears on the
-- account's first scored death or kill. The server only adds deltas (INSERT ... ON DUPLICATE
-- KEY UPDATE score = score + ?), so rooms never overwrite each other; totals are clamped to the
-- column ranges. score is signed and may go below zero. Deleting an account deletes its row.
CREATE TABLE IF NOT EXISTS rankings (
  account_id INT UNSIGNED NOT NULL,
  score      INT          NOT NULL DEFAULT 0,
  kills      INT UNSIGNED NOT NULL DEFAULT 0,
  deaths     INT UNSIGNED NOT NULL DEFAULT 0,
  updated_at DATETIME     NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (account_id),
  -- The ranking page (P7/S8): best first, ties by account id.
  KEY ix_score (score DESC, account_id),
  CONSTRAINT fk_rankings_account FOREIGN KEY (account_id) REFERENCES accounts (account_id) ON DELETE CASCADE
) ENGINE = InnoDB DEFAULT CHARSET = utf8mb4 COLLATE = utf8mb4_0900_ai_ci;
