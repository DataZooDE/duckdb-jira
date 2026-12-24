#!/usr/bin/env bash
# Upload one built extension, gzipped, under its version and as the latest one of its DuckDB version and platform. The
# layout is the one of the sibling extensions. The file is uploaded as built: it ends with the empty signature that
# DuckDB expects of an unsigned extension.
# Usage: extension-upload.sh <name> <extension_version> <duckdb_version> <arch> <s3_bucket> [<directory of the file>]
set -euo pipefail
[ $# -ge 5 ] && [ -n "$5" ] || { echo "usage: $0 <name> <extension_version> <duckdb_version> <arch> <bucket>" >&2; exit 2; }
ext="${6:-/tmp/extension}/$1.duckdb_extension"
gzip -c "$ext" >"$ext.gz"
aws s3 cp "$ext.gz" "s3://$5/$1/$2/$3/$4/$1.duckdb_extension.gz" --acl public-read
aws s3 cp "$ext.gz" "s3://$5/$3/$4/$1.duckdb_extension.gz" --acl public-read
