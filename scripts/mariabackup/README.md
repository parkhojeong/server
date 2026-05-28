# MariaDB Backup Wrapper

A drop-in `mariabackup`-compatible shell wrapper that translates the
familiar CLI into MariaDB's server-side `BACKUP SERVER` SQL command.
Lets DBAs migrate to BACKUP SERVER without changing existing scripts.

## Overview

`mariabackup.sh` masks the traditional `mariabackup` binary. With
`--backup`, it parses MariaBackup options, sets the matching globals
(`backup_include`, `backup_exclude`, `innodb_log_archive_start`) via
the `mariadb` client, then issues `BACKUP SERVER TO '<dir>'`.
Optional streaming, compression, and encryption are shell
pipelines layered on the resulting directory. All actual
backup work happens server-side.

**Prerequisites:** MariaDB with BACKUP SERVER support, `mariadb`
client in `PATH`, an account with `BACKUP SERVER` + `SET GLOBAL`
privileges, and `innodb_log_archive=ON` if using `--incremental-basedir`.

---

## --backup

### Description

Creates a backup using `BACKUP SERVER`. Produces a backup directory
with data files, redo logs, and `backup.cnf` carrying LSN metadata.

### Structure

```
mariabackup.sh --backup --target-dir=DIRECTORY [OPTIONS]
``'

### Options

| Option                       | Description                                                              |
| ---------------------------- | ------------------------------------------------------------------------ |
| `--target-dir=DIR`           | **(required)** Backup destination                                        |
| `--incremental-basedir=DIR`  | Incremental backup based on a prior full backup                          |
| `--stream=mbstream`          | Stream the backup to stdout as a tar archive                             |
| `--databases=REGEX`          | Include pattern (comma-separated list supported)                         |
| `--databases-exclude=REGEX`  | Exclude pattern (comma-separated list supported)                         |
| `--tables=REGEX`             | Table-level include (used only if `--databases` not set)                 |
| `--tables-exclude=REGEX`     | Table-level exclude (used only if `--databases-exclude` not set)         |
| `--tables-file=FILE`         | File of `database.table` entries, one per line, merged into `--tables`   |
| `--compress`                 | Pipe stream through `gzip` (or `pigz` if `--compress-threads` is set)    |
| `--compress-threads=N`       | Use `pigz -p N` instead of `gzip`                                        |
| `--encrypt=ALG`              | Pipe stream through `openssl enc -ALG -salt -pbkdf2`                     |

**Connection options** (forwarded to the `mariadb` client):
`--user`/`-u`, `--password`/`-p`, `--host`/`-h`, `--port`/`-P`,
`--socket`/`-S`, `--defaults-file`, `--defaults-extra-file`.

**Silently ignored** (BACKUP SERVER handles server-side):
`--parallel`, `--throttle`, `--no-lock`, `--safe-slave-backup`.


**Precedence:**

- `--databases` wins over `--tables`; `--databases-exclude` wins over
  `--tables-exclude` (the loser is ignored with a warning).
- `--tables-exclude` wins over `--tables`.
- `--tables-file` is merged into `--tables`.

### BACKUP SERVER Mapping

```sql
SET GLOBAL innodb_log_archive_start=<lsn>;  -- only for --incremental-basedir
SET GLOBAL backup_include='<pattern>';      -- only if include built
SET GLOBAL backup_exclude='<pattern>';      -- only if exclude built
BACKUP SERVER TO '/path/to/backup';
```

The patterns and LSNs land in `backup.cnf` inside the target directory.

---

### --target-dir

#### Description

Backup destination directory. Required. Must not already exist; parent
must exist and be writable.

#### BACKUP SERVER Mapping

```sql
BACKUP SERVER TO '/path/to/backup';
```
---

### --incremental-basedir

#### Description

Creates an incremental backup containing only redo logs since the base
backup. The wrapper reads `innodb_log_recovery_target` from the base
`backup.cnf` and sets `innodb_log_archive_start` to that LSN.

Requires `innodb_log_archive=ON` on the server.

#### BACKUP SERVER Mapping

```bash
BASE_LSN=$(grep ^innodb_log_recovery_target /base/backup.cnf | cut -d= -f2)
mariadb -e "SET GLOBAL innodb_log_archive_start=$BASE_LSN"
mariadb -e "BACKUP SERVER TO '/incremental/path'"
```
---

### --stream

#### Description

Streams the backup directory to stdout as a tar archive. Only
`mbstream` is supported (mapped to `tar`). The included `mbstream.sh`
wrapper drops mbstream-specific flags (`-p`/`--parallel`) so legacy
pipelines keep working.

#### BACKUP SERVER Mapping

```bash
mariadb -e "BACKUP SERVER TO '/tmp/backup'"
tar -c -f - -C /tmp/backup .
```
---

### --compress

#### Description

Pipes the stream through `gzip` (or `pigz` if `--compress-threads` is
set). Implies `--stream=mbstream`. The compression algorithm argument
(e.g. `--compress=quicklz`) is accepted for CLI compatibility but
ignored; output is always gzip-compatible.

#### BACKUP SERVER Mapping

```bash
mariadb -e "BACKUP SERVER TO '/tmp/backup'"
tar -c -f - -C /tmp/backup . | gzip
```

---

### --compress-threads

#### Description

Switches compression from `gzip` to `pigz -p N`. Implies `--compress`.

#### BACKUP SERVER Mapping

```bash
tar -c -f - -C /tmp/backup . | pigz -p N
```

---

### --encrypt

#### Description

Pipes the stream through `openssl enc -ALG -salt -pbkdf2`. Implies
`--stream=mbstream`. Combines with `--compress`: compression runs
before encryption.

#### BACKUP SERVER Mapping

```bash
tar -c -f - -C /tmp/backup . \
    | gzip \                                    # if --compress
    | openssl enc -aes-256-cbc -salt -pbkdf2
```
---


## backup.cnf Format

Auto-generated by `BACKUP SERVER` inside the target directory.

```ini
[mariadbd]
datadir=/backup/partial
innodb_log_recovery_start=12288
innodb_log_recovery_target=15000
backup_include=^prod\..*
backup_exclude=^prod\.temp.*,^prod\.cache.*
```

| Field                         | Description                                  |
| ----------------------------- | -------------------------------------------- |
| `datadir`                     | Backup directory path                        |
| `innodb_log_recovery_start`   | Starting LSN for redo log scanning           |
| `innodb_log_recovery_target`  | Stopping LSN for applying redo log           |
| `backup_include`              | Include pattern, partial backups only        |
| `backup_exclude`              | Exclude pattern, partial backups only        |

For a full backup, `_start` equals `_target`. For an incremental,
`_target` advances past `_start`. The include/exclude lines are
omitted when no filter was applied.

---

## BACKUP SERVER Variables

| Variable                    | Type           | Description                                                                  |
| --------------------------- | -------------- | ---------------------------------------------------------------------------- |
| `innodb_log_archive`        | Boolean        | Enables redo log archiving. Must be `ON` for incremental backups.            |
| `innodb_log_archive_start`  | Integer (LSN)  | LSN from which to preserve archived redo logs. Set by `--incremental-basedir`.|
| `innodb_log_archive_target` | Integer (LSN)  | LSN to which redo log should be applied
| `backup_include`            | String (POSIX ERE) | Comma-separated patterns matched against `db.table` (literal `.`). Same syntax as original `mariabackup --tables`. |
| `backup_exclude`            | String (POSIX ERE) | Comma-separated patterns matched against `db.table`. Beats `backup_include` on overlap. |

All are global. Wrapper sets them via `SET GLOBAL`, then runs
`BACKUP SERVER`. Final patterns are also written into `backup.cnf` for
restore tooling.

---
