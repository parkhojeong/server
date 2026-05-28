#!/bin/bash
# MariaDB Backup Wrapper - BACKUP SERVER compatibility layer
#
# --backup is translated to BACKUP SERVER SQL commands.

# Default values
MODE=""
TARGET_DIR=""
STREAM_FORMAT=""
INCREMENTAL_BASEDIR=""
COMPRESS=""
COMPRESS_THREADS=""
ENCRYPT=""
DATABASES_PATTERN=""
DATABASES_EXCLUDE_PATTERN=""
TABLES_PATTERN=""
TABLES_EXCLUDE_PATTERN=""
TABLES_FILE=""
MARIADB_OPTS=""

for arg in "$@"; do
    case "$arg" in
        --prepare|--copy-back|--move-back)
            echo "Error: $arg is not supported yet. Only --backup is implemented." >&2
            exit 1
            ;;
    esac
done

# Parse options
while [[ $# -gt 0 ]]; do
    case "$1" in
        --backup)
            MODE="backup"
            shift
            ;;
        --target-dir=*)
            TARGET_DIR="${1#*=}"
            shift
            ;;
        --stream=*)
            STREAM_FORMAT="${1#*=}"
            shift
            ;;
        --incremental-basedir=*)
            INCREMENTAL_BASEDIR="${1#*=}"
            shift
            ;;
        --databases=*)
            # Database include pattern - takes precedence over --tables
            DATABASES_PATTERN="${1#*=}"
            shift
            ;;
        --databases-exclude=*)
            # Database exclude pattern - takes precedence over --tables-exclude
            DATABASES_EXCLUDE_PATTERN="${1#*=}"
            shift
            ;;
        --tables=*)
            # Table include pattern - filtered by --databases if present
            TABLES_PATTERN="${1#*=}"
            shift
            ;;
        --tables-exclude=*)
            # Table exclude pattern - takes precedence over --tables
            TABLES_EXCLUDE_PATTERN="${1#*=}"
            shift
            ;;
        --tables-file=*)
            # File containing list of tables (database.table format, one per line)
            TABLES_FILE="${1#*=}"
            shift
            ;;
        --user=*|--password=*|--host=*|--port=*|--socket=*)
            # Connection options (long form) - pass through to mariadb client
            MARIADB_OPTS="$MARIADB_OPTS $1"
            shift
            ;;
        -u|-p|-h|-P|-S)
            # Short form. If the next argv looks like a value (not another
            # flag), consume it as well — supports both `-u USER` and bare
            # `-p` (which mariadb client treats as a password prompt).
            if [[ -n "${2-}" && "$2" != -* ]]; then
                MARIADB_OPTS="$MARIADB_OPTS $1 $2"
                shift 2
            else
                MARIADB_OPTS="$MARIADB_OPTS $1"
                shift
            fi
            ;;
        -u*|-p*|-h*|-P*|-S*)
            # Bundled short form: -uUSER, -pSECRET, -hHOST, ...
            MARIADB_OPTS="$MARIADB_OPTS $1"
            shift
            ;;
        --defaults-file=*|--defaults-extra-file=*)
            # Config file options - pass through to mariadb client
            MARIADB_OPTS="$MARIADB_OPTS $1"
            shift
            ;;
        --compress|--compress=*)
            # Enable compression - will pipe through gzip/pigz
            COMPRESS="yes"
            if [[ "$1" == --compress=* ]]; then
                # Ignore compression algorithm, always use gzip/pigz
                shift
            else
                shift
            fi
            ;;
        --compress-threads=*)
            # Set compression threads for pigz
            COMPRESS_THREADS="${1#*=}"
            shift
            ;;
        --encrypt=*)
            # Enable encryption - will pipe through openssl
            ENCRYPT="${1#*=}"
            shift
            ;;
        --parallel=*)
            # Silently ignored - BACKUP SERVER handles parallelism internally
            shift
            ;;
        --throttle=*)
            # Silently ignored - use server I/O settings instead
            shift
            ;;
        --no-lock)
            # Silently ignored - BACKUP SERVER manages locking automatically
            shift
            ;;
        --safe-slave-backup)
            # Silently ignored - BACKUP SERVER handles replication consistency
            shift
            ;;
        *)
            shift
            ;;
    esac
done

# Validate target directory
if [[ -z "$TARGET_DIR" ]]; then
    echo "Error: --target-dir required" >&2
    exit 1
fi

# Validate target directory doesn't already exist (prevents overwrites)
if [[ -e "$TARGET_DIR" ]]; then
    echo "Error: Target directory already exists: $TARGET_DIR" >&2
    echo "Remove it first or choose a different target directory" >&2
    exit 1
fi

# Validate parent directory exists and is writable
PARENT_DIR="$(dirname "$TARGET_DIR")"
if [[ ! -d "$PARENT_DIR" ]]; then
    echo "Error: Parent directory does not exist: $PARENT_DIR" >&2
    exit 1
fi

if [[ ! -w "$PARENT_DIR" ]]; then
    echo "Error: Parent directory is not writable: $PARENT_DIR" >&2
    exit 1
fi

# If compress or encrypt is specified, force streaming
if [[ -n "$COMPRESS" || -n "$ENCRYPT" ]]; then
    if [[ -z "$STREAM_FORMAT" ]]; then
        STREAM_FORMAT="mbstream"
    fi
fi

# Handle incremental backup
if [[ -n "$INCREMENTAL_BASEDIR" ]]; then
    # Validate base backup directory
    if [[ ! -d "$INCREMENTAL_BASEDIR" ]]; then
        echo "Error: Base backup directory does not exist: $INCREMENTAL_BASEDIR" >&2
        exit 1
    fi
    # Validate backup.cnf exists
    if [[ ! -f "$INCREMENTAL_BASEDIR/backup.cnf" ]]; then
        echo "Error: backup.cnf not found in base backup directory: $INCREMENTAL_BASEDIR" >&2
        exit 1
    fi
    # Read LSN from base backup
    BASE_LSN=$(grep "^innodb_log_recovery_target" "$INCREMENTAL_BASEDIR/backup.cnf" | cut -d= -f2 | tr -d ' ')
    if [[ -z "$BASE_LSN" ]]; then
        echo "Error: Could not read innodb_log_recovery_target from $INCREMENTAL_BASEDIR/backup.cnf" >&2
        exit 1
    fi
    echo "Base backup LSN: $BASE_LSN" >&2
    echo "Setting archive start: SET GLOBAL innodb_log_archive_start=$BASE_LSN" >&2
    # Set archive start point
    mariadb $MARIADB_OPTS -e "SET GLOBAL innodb_log_archive_start=$BASE_LSN"
fi

# Build backup include/exclude patterns with proper precedence
#
# Pattern Mapping to BACKUP SERVER:
# ----------------------------------
# MariaDB Backup has 4 separate options for filtering:
#   --databases=REGEX         : Filter databases (takes precedence)
#   --databases-exclude=REGEX : Exclude databases (takes precedence over --databases)
#   --tables=REGEX            : Filter tables (within databases if --databases specified)
#   --tables-exclude=REGEX    : Exclude tables (takes precedence over --tables)
#   --tables-file=FILE        : List of tables (combined with --tables)
#
# BACKUP SERVER has only 2 global variables:
#   backup_include : Single regex pattern for inclusion
#   backup_exclude : Single regex pattern for exclusion
#
# Precedence Rules (from MariaDB Backup documentation):
#   1. --databases / --databases-exclude take precedence over --tables / --tables-exclude
#   2. --tables-exclude takes precedence over --tables
#   3. If both --databases and --tables are specified, they should be combined
#
# Current Implementation:
#   - If --databases specified: use it for backup_include (ignores --tables)
#   - If --tables specified (no --databases): use it for backup_include
#   - If --databases-exclude specified: use it for backup_exclude (ignores --tables-exclude)
#   - If --tables-exclude specified (no --databases-exclude): use it for backup_exclude
#   - --tables-file is converted to regex and merged with --tables
#
# Limitation:
#   BACKUP SERVER exposes a single backup_include, so --databases and
#   --tables cannot both be applied. When both are given, --tables is
#   dropped (with a warning) and only --databases is used. Fold both
#   levels into one --databases pattern instead.
#
#   Example of the limitation:
#     --databases='test' --tables='^.*\.nodes_.*'
#       → SET GLOBAL backup_include='test'   (--tables IGNORED)
#       → backs up everything matching 'test', not just nodes_ tables
#
#     Correct rewrite (one combined pattern):
#     --databases='^test\.nodes_.*'
#       → SET GLOBAL backup_include='^test\.nodes_.*'
#
# Example Mappings:
#   --databases='^test\..*'
#     → SET GLOBAL backup_include='^test\..*'
#
#   --tables='^.*\.nodes_.*'
#     → SET GLOBAL backup_include='^.*\.nodes_.*'
#
#   --databases='^test\..*' --tables='^.*\.nodes_.*'
#     → SET GLOBAL backup_include='^test\..*' (--tables ignored, precedence rule)
#
#   --databases='^test\..*' --databases-exclude='^test\.temp.*'
#     → SET GLOBAL backup_include='^test\..*'
#     → SET GLOBAL backup_exclude='^test\.temp.*'
#
#   --tables-file=/path/to/file (containing: prod.users, prod.orders)
#     → SET GLOBAL backup_include='prod[.]users,prod[.]orders'
#       (--tables-file escapes the dot as [.]; see the conversion below)

FINAL_INCLUDE=""
FINAL_EXCLUDE=""

# Process --tables-file if specified
if [[ -n "$TABLES_FILE" ]]; then
    if [[ ! -f "$TABLES_FILE" ]]; then
        echo "Error: Tables file not found: $TABLES_FILE" >&2
        exit 1
    fi
    # Read file and build comma-separated pattern
    # Format: database.table (one per line)
    TABLES_FROM_FILE=""
    while IFS= read -r line || [[ -n "$line" ]]; do
        # Skip empty lines and comments
        [[ -z "$line" || "$line" =~ ^[[:space:]]*# ]] && continue
        # Convert database.table to database[.]table regex
        table_pattern="${line//./[.]}"
        if [[ -z "$TABLES_FROM_FILE" ]]; then
            TABLES_FROM_FILE="$table_pattern"
        else
            TABLES_FROM_FILE="$TABLES_FROM_FILE,$table_pattern"
        fi
    done < "$TABLES_FILE"
    # Add to TABLES_PATTERN
    if [[ -n "$TABLES_PATTERN" ]]; then
        TABLES_PATTERN="$TABLES_PATTERN,$TABLES_FROM_FILE"
    else
        TABLES_PATTERN="$TABLES_FROM_FILE"
    fi
fi

# Build include pattern
if [[ -n "$DATABASES_PATTERN" ]]; then
    # --databases takes precedence
    FINAL_INCLUDE="$DATABASES_PATTERN"
    # Warn if --tables is also specified (will be ignored)
    if [[ -n "$TABLES_PATTERN" ]]; then
        echo "Warning: --tables='$TABLES_PATTERN' is ignored because --databases takes precedence" >&2
        echo "  To filter both database and tables, use combined pattern:" >&2
        echo "  Example: --databases='$DATABASES_PATTERN' (combine patterns manually)" >&2
    fi
elif [[ -n "$TABLES_PATTERN" ]]; then
    # Use --tables if no --databases specified
    FINAL_INCLUDE="$TABLES_PATTERN"
fi

# Build exclude pattern
if [[ -n "$DATABASES_EXCLUDE_PATTERN" ]]; then
    # --databases-exclude takes precedence
    FINAL_EXCLUDE="$DATABASES_EXCLUDE_PATTERN"
elif [[ -n "$TABLES_EXCLUDE_PATTERN" ]]; then
    # Use --tables-exclude if no --databases-exclude specified
    FINAL_EXCLUDE="$TABLES_EXCLUDE_PATTERN"
fi

# Set backup patterns
if [[ -n "$FINAL_INCLUDE" ]]; then
    echo "Setting backup_include='$FINAL_INCLUDE'" >&2
    mariadb $MARIADB_OPTS -e "SET GLOBAL backup_include='$FINAL_INCLUDE'"
fi

if [[ -n "$FINAL_EXCLUDE" ]]; then
    echo "Setting backup_exclude='$FINAL_EXCLUDE'" >&2
    mariadb $MARIADB_OPTS -e "SET GLOBAL backup_exclude='$FINAL_EXCLUDE'"
fi

# Execute BACKUP SERVER
SQL="BACKUP SERVER TO '$TARGET_DIR'"
echo "Executing: $SQL" >&2
mariadb $MARIADB_OPTS -e "$SQL"

# Handle streaming with compression and encryption
if [[ -n "$STREAM_FORMAT" ]]; then
    case "$STREAM_FORMAT" in
        mbstream)
            echo "Creating tar stream from $TARGET_DIR" >&2
            # Get the directory where this script is located
            SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
            # Build pipeline: mbstream -> compress -> encrypt
            if [[ -n "$COMPRESS" && -n "$ENCRYPT" ]]; then
                # Compress and encrypt
                if [[ -n "$COMPRESS_THREADS" ]]; then
                    echo "Compressing with pigz -p $COMPRESS_THREADS and encrypting with $ENCRYPT" >&2
                    "$SCRIPT_DIR/mbstream.sh" -c -f - -C "$TARGET_DIR" . | pigz -p "$COMPRESS_THREADS" | openssl enc -"$ENCRYPT" -salt -pbkdf2
                else
                    echo "Compressing with gzip and encrypting with $ENCRYPT" >&2
                    "$SCRIPT_DIR/mbstream.sh" -c -f - -C "$TARGET_DIR" . | gzip | openssl enc -"$ENCRYPT" -salt -pbkdf2
                fi
            elif [[ -n "$COMPRESS" ]]; then
                # Compress only
                if [[ -n "$COMPRESS_THREADS" ]]; then
                    echo "Compressing with pigz -p $COMPRESS_THREADS" >&2
                    "$SCRIPT_DIR/mbstream.sh" -c -f - -C "$TARGET_DIR" . | pigz -p "$COMPRESS_THREADS"
                else
                    echo "Compressing with gzip" >&2
                    "$SCRIPT_DIR/mbstream.sh" -c -f - -C "$TARGET_DIR" . | gzip
                fi
            elif [[ -n "$ENCRYPT" ]]; then
                # Encrypt only
                echo "Encrypting with $ENCRYPT" >&2
                "$SCRIPT_DIR/mbstream.sh" -c -f - -C "$TARGET_DIR" . | openssl enc -"$ENCRYPT" -salt -pbkdf2
            else
                # Stream only
                "$SCRIPT_DIR/mbstream.sh" -c -f - -C "$TARGET_DIR" .
            fi
            ;;
        *)
            echo "Error: Unsupported stream format: $STREAM_FORMAT (only mbstream is supported)" >&2
            exit 1
            ;;
    esac
fi
