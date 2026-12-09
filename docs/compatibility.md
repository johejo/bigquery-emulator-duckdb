# Query and API limits

This page records emulator-specific limits and behavior that the generated [SQL](sql.md),
[DDL option](options.md), [function](functions.md) and [REST](api.md) support tables cannot
show. For supported features, use BigQuery's documentation for their normal semantics. The tables check execution, not
agreement with BigQuery's results or metadata.

Deliberate compatibility exceptions are listed in the [README](../README.md#compatibility).
Storage API usage and limits are in its [guide](storage-api.md).

Use the generated tables for supported and rejected forms; the sections below describe
cross-cutting restrictions and behavior that needs more than a support status.

- [Jobs](#jobs), [datasets](#datasets) and [tables](#tables): lifecycle and metadata.
- [Types](#types) and [result schemas and values](#result-schemas-and-values): value-level limits.
- [UDFs](#user-defined-functions), [scripts and transactions](#scripts-and-transactions),
  and [stored procedures](#stored-procedures): execution limits.
- [External tables](external-tables.md): source formats and conversion details.
- [Graphs](#graphs), [approximate aggregates](#approximate-aggregates) and
  [differential privacy](#differential-privacy): feature-specific limits.

## Jobs

Jobs finish before `jobs.insert` or `jobs.query` returns. Consequently, `jobs.cancel` returns the
finished job, and `jobs.list` returns no jobs for a `stateFilter` of `pending` or `running`.
Unsupported SQL constructs fail as `invalidQuery`, naming the construct.

Multi-statement queries create no child jobs: `jobs.list` omits them and rejects `parentJobId`.

### Locations

Copies across dataset locations are unsupported. To retrieve, cancel or delete a job outside the
`US` and `EU` multi-regions, supply its location to `jobs.get`, `jobs.getQueryResults`,
`jobs.cancel` or `jobs.delete`.

### Loads, extracts and copies

Loads and extracts also accept local paths. Their limits are:

- GeoParquet requires binary WKB geometry columns in CRS84 (the default when `crs` is omitted).
  Other encodings, coordinate reference systems and coordinate epochs are unsupported, as are
  loads combining files with differing GeoParquet metadata or explicitly mapping geometry to a
  non-GEOGRAPHY field. Planar polygons with an edge along a pole are unsupported.
- Parquet files with differing schemas cannot load if one contains a nullable LIST or a
  single-field group that DuckDB reads as its field, including a LIST without
  `parquetOptions.enableListInference`.
- Query and load jobs cannot partition or cluster their destination table. Loads reject
  `destinationTableProperties`, and replacement of an existing table with `autodetect` for
  formats other than CSV.
- CSV loads take `quote`, a single ASCII character other than a line break or the delimiter,
  `allowQuotedNewlines`, `allowJaggedRows`, `ignoreUnknownValues`, `nullMarker`, `nullMarkers` and
  `preserveAsciiControlCharacters`. Other CSV options are unsupported.
- CSV schema detection, which a load also performs when neither it nor its destination gives a
  schema, takes one file, rejects header names with a form feed or vertical tab, and takes none
  of the options above.
- Extracts write the whole table to one file and reject INTERVAL and RANGE columns, and in
  Parquet, GEOGRAPHY fields that are REPEATED in a RECORD, nested in more than one RECORD or in a
  REPEATED RECORD.
  BIGNUMERIC Parquet output uses `DECIMAL(76, 38)` with `BYTE_ARRAY` rather than
  `FIXED_LEN_BYTE_ARRAY`. GEOGRAPHY Parquet output is the WKB of `ST_ASBINARY`, with GeoParquet
  1.0.0 metadata that gives each column only its encoding, spherical edges and an empty list of
  geometry types.
- A copy job's `destinationExpirationTime` is accepted only when creating its destination.
- Copy jobs with `operationType` `SNAPSHOT`, `RESTORE` or `CLONE` take one source table without a
  default rounding mode and create their destination with `WRITE_EMPTY`; a `RESTORE` can also
  replace a table with `WRITE_TRUNCATE`, and a `CLONE` cannot copy a table snapshot.

## Datasets

BigQuery Omni locations and access controls are unsupported.
`datasets.patch` and `datasets.update` reject changes to the dataset's location.

`INFORMATION_SCHEMA.SCHEMATA` returns NULL last modified times and NULL options other than the
location. Datasets created before the emulator recorded creation times have no `creationTime`
in `datasets.get`, and NULL creation times in `SCHEMATA`.

### Case sensitivity

REST `isCaseInsensitive` accepts the string `"false"` only when the setting is already false.
REST NULL is supported only by `datasets.patch`. Non-ASCII table names in a case-insensitive
dataset are unsupported, including enabling the setting on a dataset containing such names.

## Tables

### External tables

See [External table limits](external-tables.md) for Parquet, CSV, JSON and Bigtable reads,
object tables, schema detection, type conversions, Hive partitioning and metadata updates.

### Resource tags

DDL `tags` and REST `resourceTags` share stored metadata for datasets, tables and views,
including materialized views and table snapshots. Tags do not enforce access controls or
require Cloud Resource Manager tag definitions; see the [IAM exception](../README.md#compatibility).

Empty tag patches on tagged datasets, NULL dataset tags, NULL `resourceTags` in full REST
updates, and copying tagged tables through copy jobs are unsupported until their metadata
behavior is verified. Use DDL `SET OPTIONS (tags = ...)` or a full REST update to replace tags.

BigQuery returns no tag option row after clearing tags, although its
[tag documentation](../third_party/bigquery_docs/tags.md) says that untagged resources
return an empty array. The recorded BigQuery cases retain the project and run that established
this behavior.

### Options and expiration

[options.md](options.md) lists the DDL options the emulator accepts. See
[Partition expiration](#partition-expiration) for its limits.

DDL option values accept literals and constant expressions using query parameters and supported
scalar functions. Other expressions, such as a parenthesized script variable, are unsupported.

Datasets, tables and views created before DDL label order was recorded list labels in key order until
`SET OPTIONS (labels = ...)` replaces them.

Expired tables and views are deleted when the catalog is read, including before query analysis,
except by statements in a transaction, which can still read a table that expires while the
transaction is open.
Tables and views created before the emulator recorded creation times have no `creationTime` in
`tables.get`, and NULL creation times in `INFORMATION_SCHEMA.TABLES`.

### Partitioning and clustering

Ingestion-time partitioning (`_PARTITIONTIME`, `_PARTITIONDATE`) is unsupported.
`INFORMATION_SCHEMA.PARTITIONS` counts rows when queried. Storage byte counts are 0,
including `tables.get`'s `numBytes`; partition `last_modified_time` is NULL and storage tier is
always `ACTIVE`.

For `require_partition_filter`, transforms of temporal partition keys are limited to `DATE_ADD`,
`DATE_SUB`, `EXTRACT(YEAR FROM ...)`, `DATE_TRUNC`, `DATE` and `TIMESTAMP_TRUNC`, with constant
arguments besides the key. Projections propagate filters through direct column renames only. Outer
predicates do not propagate through aggregation, LIMIT or other scan boundaries.
The option cannot be enabled on an unpartitioned table or view.

### Partition expiration

Partition expiration applies only to tables partitioned by a DATE, DATETIME or TIMESTAMP column.
The emulator keeps the rows of expired partitions and hides them from reads and DML, so removing
or extending expiration shows them again, and time travel applies the expiration in effect at the
requested time. A read fails as unsupported when a partition has expired since its expiration was
last set, because when BigQuery hides such a partition has not been verified.

These operations are unsupported:

- On a table whose partitions have ever had an expiration: reads in an explicit transaction, by
  dry runs, by queries with a destination table and through the Storage Read API.
- On a table with partition expiration: loads, `tabledata.insertAll`, Storage Write, copy and
  extract jobs, and use as a query destination or as the source of `CREATE TABLE LIKE`, `COPY`,
  `CLONE` or `CREATE SNAPSHOT TABLE`.
- In a dataset with a default partition expiration: `CREATE TABLE LIKE`, `COPY`, `CLONE` and
  `CREATE SNAPSHOT TABLE` of partitioned tables, and partitioned destinations that load, copy or
  query jobs create.

### Column defaults

Parameterized columns accept literal defaults only. `tables.update` and `tables.patch` cannot
add a new column with a default, and the Storage Write API cannot write to a table with defaults.

### Primary and foreign keys

Tables keep primary and foreign keys from `CREATE TABLE`, `ALTER TABLE` and REST `tableConstraints`.
`tables.get`, `INFORMATION_SCHEMA.TABLE_CONSTRAINTS` and `INFORMATION_SCHEMA.KEY_COLUMN_USAGE`
report them. DDL can mix named and unnamed foreign keys; REST cannot create a table with both.

Foreign keys must reference the complete primary key of a managed table, with matching scalar
column types, canonical table references and column names in their schema's case. Parameterized
or collated columns, references to views or snapshots, temporary-table foreign keys, and reserved
constraint names are rejected. Duplicate constraint names in `CREATE TABLE` and REST are unsupported.
`ALTER TABLE ADD FOREIGN KEY` supports named and unnamed keys and `IF NOT EXISTS`.
`DROP CONSTRAINT` matches foreign key names case-insensitively and supports `IF EXISTS`.

A table with foreign keys supports `ALTER TABLE SET OPTIONS`, `ADD FOREIGN KEY`, `DROP CONSTRAINT`,
`DROP COLUMN`, and `ALTER COLUMN SET DEFAULT` or `DROP DEFAULT`, subject to key-column restrictions.
REST metadata updates can preserve or clear existing foreign keys, but cannot add or replace their definitions;
REST schema changes are unsupported. Copy jobs from or into tables with foreign keys are
unsupported; SQL `CREATE TABLE LIKE`, `COPY`, `CLONE` and `CREATE SNAPSHOT TABLE` preserve them.
Replacing or expiring a referenced table, changing its schema or primary key through REST, and
deleting a dataset referenced from outside it are unsupported.

Foreign keys on views and `tableConstraints` on materialized views are unsupported until
BigQuery's behavior is verified.

### Time travel

`FOR SYSTEM_TIME AS OF` uses the dataset's `max_time_travel_hours` setting (REST
`maxTimeTravelHours`), defaulting to seven days. Setting the REST field to `null` is unsupported;
DDL can clear the option with `NULL`. Time travel is unsupported:

- before the table was created, including a table it replaced by `CREATE OR REPLACE TABLE` or a
  job's `WRITE_TRUNCATE`, before `ALTER TABLE ADD COLUMN` or `DROP COLUMN`, and before
  `tables.patch` or `tables.update` changed its columns;
- on temporary tables;
- for times other than a query parameter, a script variable, or `CURRENT_TIMESTAMP()` with
  `TIMESTAMP_ADD` or `TIMESTAMP_SUB`, since BigQuery evaluates the time in America/Los_Angeles.

### Row access policies

Queries, views and extracts show the rows of the
[row access policies](../third_party/bigquery_docs/row-level-security-intro.md) that grant the
`--session-user` identity access: `user:` and `serviceAccount:` grantees that name it, and
`allUsers` and `allAuthenticatedUsers`, which include everyone. The emulator does not know who
belongs to a group, a domain or a federated principal, so a read that such a grantee could widen is
unsupported, as is every read that depends on a grantee without `--session-user`. Grantees are not
checked to exist, which BigQuery checks with IAM. DML, `tabledata.list`, `CREATE TABLE COPY`,
`CLONE` and `CREATE SNAPSHOT TABLE` require a `TRUE` filter that grants the session user access,
as BigQuery's
[TRUE filter](../third_party/bigquery_docs/using-row-level-security-with-features.md) does.
The Storage Read API, which that page lists among them, returns the rows the policies grant
without one, as BigQuery does.

`CREATE ROW ACCESS POLICY` takes only tables the emulator stores, not external tables, and its
filter cannot read other tables or use parameters or variables. Graph queries cannot read tables
with policies. Copies of one table give the destination the source's policies,
added to those of a table a copy job appends to. A query job's `WRITE_TRUNCATE` drops a
destination's policies. Copy jobs of several tables or snapshots, loads and the Storage Write API
are unsupported on tables with policies.

### Schema changes

`tables.patch` and `tables.update` change schema, view definition, description, friendly name,
labels, clustering, default rounding mode and expiration; other fields set to other than their
defaults are unsupported. Partitioning and
a view's schema cannot change. For resource tags, see [Resource tags](#resource-tags).
`tables.update` keeps a schema or view definition omitted from the request.
Storage writes require a schema, including for a table created by `tables.insert` without one.

### Views

Temporary, recursive and value-table views, and views that read temporary tables, are unsupported.

Logical views may use `SECURE_CONTEXT`, but requests cannot supply secure context values, so
queries on those views fail with a missing-value error.

Queries resolve views using the current definitions of persistent SQL UDFs and table functions.
A changed UDF return type is reflected in query results, while the stored view schema stays
unchanged.

### Materialized views

Materialized views are limited to a single managed base table, projections, filters and
`COUNT`, `COUNTIF`, `SUM`, `MIN`, `MAX` and `AVG`, with aggregate results used directly as outputs.
Distinct aggregates, grouping sets, nested aggregation, joins, subqueries, CTEs, ordering, limits,
view and snapshot references, and explicit output column lists are unsupported.

Partitioning, clustering and replicas are unsupported. `ALTER MATERIALIZED VIEW` supports only
metadata options; refresh, staleness and encryption options remain unsupported, as listed in
[options.md](options.md#alter-materialized-view-set-options). The API accepts the
default `enableRefresh: true` and `allowNonIncrementalDefinition: false`; changing the definition
or refresh settings through `tables.patch` or `tables.update` is unsupported. Metadata-only
updates preserve the definition and materialized-view type.

See the [README compatibility exceptions](../README.md#compatibility) for refresh state and storage statistics.

## Types

### STRUCT values

An empty `STRUCT<>` can be passed only to JSON functions, `CONTAINS_SUBSTR` and ARRAY constructors; aggregates and
other functions reject it. BigQuery's restrictions on empty STRUCTs in query results also apply.

### INTERVAL values

INTERVAL arithmetic is limited to `+`, `-`, unary `-`, multiplication by INT64 and division by
INT64, and subtraction between DATE, DATETIME, TIMESTAMP or TIME values. Other limits are:

- `PARTITION BY` over ARRAYs containing INTERVAL values is unsupported.
- Aggregate and analytic functions are limited to `SUM`, `AVG`, `ARRAY_AGG`, `ARRAY_CONCAT_AGG`,
  `ANY_VALUE`, `COUNT`, `MIN`, `MAX`, `MIN_BY`, `MAX_BY` and navigation functions, subject to
  BigQuery's own restrictions on INTERVAL inputs.
- JSON conversions are limited to `TO_JSON`, `TO_JSON_STRING`, `JSON_ARRAY`, `JSON_OBJECT` and
  `JSON_SET`.
- Loads accept only CSV, with the full `Y-M D H:M:S[.F]` form. Extracts and Storage API reads
  are unsupported.

### Collation

[Collation](../third_party/bigquery_docs/reference/standard-sql/collation-concepts.md) support
is listed in [sql.md](sql.md#collation) and [functions.md](functions.md). `und:ci` uses
GoogleSQL's collator, ICU's root locale at secondary strength, whose Unicode data can order
some strings differently from BigQuery's.

Default collations on views remain unsupported.

### RANGE values

Functions over RANGE values are limited to range functions, casts, comparisons, JSON functions,
`FORMAT`, `COUNT`, `MIN`, `MAX`, `ANY_VALUE`, `ARRAY_AGG` and navigation functions. Extracts are
unsupported. JSON and Parquet loads fail, including a Parquet group of `start` and `end` that
BigQuery loads as NULL.

### GEOGRAPHY values

- `ST_ASGEOJSON` splits lines and polygons at the antimeridian and closes polygons enclosing
  a pole along the map boundary. Tessellated coordinates can differ from BigQuery in their
  last digits; clipped polygon order, ring starts and boundary vertices can also differ, and
  lines and polygon edges through a pole can have different intermediate vertices. Polar lines
  along the antimeridian can differ in which portions are retained. Some polygons that touch
  a map corner and cross the antimeridian elsewhere are unsupported.

`ST_BOUNDINGBOX` latitude bounds can differ from BigQuery in the last floating-point bit.
`ST_SNAPTOGRID` rounds a coordinate halfway between grid lines, such as longitude 1.25 on a 0.1
degree grid, by its value after a round trip through S2's unit vectors, whose last bit depends on
the platform's math library. BigQuery rounds `ST_GEOGPOINT(1.25, -2.25)` to `POINT(1.2 -2.2)`, as
the emulator does on x86-64 Linux, while it returns `POINT(1.3 -2.3)` on arm64.

### RANGE_SESSIONIZE

The range column, partitioning columns and sessionize option must be non-NULL literals.
Value tables are unsupported.

### GAP_FILL

A query fails when a bucket reads a time point whose rows have different values, since which one
BigQuery uses depends on row order.

### VECTOR_SEARCH

The emulator has no vector indexes, so `VECTOR_SEARCH` always runs the exact brute-force search,
and the `use_brute_force` and `fraction_lists_to_search` options are validated but change
nothing. Job statistics carry no `vectorSearchStatistics`. Limits:

- No table has autonomous embedding generation, so only `ARRAY<FLOAT64>` embeddings are
  searched, and STRING and ObjectRef columns fail as they do in BigQuery without it.
- Hybrid search is unsupported.

### EXTERNAL_QUERY

Connections to PostgreSQL, MySQL and Spanner are configured with `--connection`; see the
[README](../README.md#external-queries) for setup. The connection ID,
query and options must be literals, and views that read `EXTERNAL_QUERY` are unsupported.

PostgreSQL queries are prepared during analysis and read through a read-only attachment.
Their limits are:

- Types outside BigQuery's PostgreSQL mapping are unsupported, except `name`, which reads as
  STRING. `bit` and `bit varying`, which BigQuery reads as BYTES, are also unsupported.
- Duplicate column names are unsupported.
- Only the `default_type_for_decimal_columns` option is supported.

MySQL queries use a read-only attachment. Duplicate column names, zero dates, JSON results and
types outside BigQuery's [MySQL mapping](../third_party/bigquery_docs/reference/standard-sql/federated_query_functions.md)
are unsupported. Only the `default_type_for_decimal_columns` option is supported.

Spanner queries are limited to GoogleSQL returning BOOL, BYTES, DATE, FLOAT64, INT64, JSON,
NUMERIC, STRING and TIMESTAMP, using BigQuery's
[Spanner mapping](../third_party/bigquery_docs/reference/standard-sql/federated_query_functions.md).
ARRAY, STRUCT, annotated PostgreSQL types and all nonempty options, including
`query_execution_priority`, are unsupported. Queries run as single-use, strong, read-only
transactions; query partitioning and Data Boost are not implemented.

### ObjectRef functions

`OBJ.FETCH_METADATA` reads objects from the Cloud Storage endpoint that loads read; see the
[README](../README.md#google-cloud-storage). An authorizer must name a Cloud resource connection that
`--connection PROJECT.LOCATION.CONNECTION=cloud_resource` declares; any other is recorded as a
connection that cannot be used, as BigQuery records one that does not exist. Every declared
connection can read every object, and its location is not checked against the bucket's.

`OBJ.MAKE_REF`'s JSON form, `OBJ.GET_ACCESS_URL`, `OBJ.GET_READ_URL` and `OBJ.LIST` are
unsupported.

## User-defined functions

### SQL UDFs

Persistent SQL UDF bodies require dataset-qualified table and routine references and cannot call
temporary UDFs.

### Table functions

Only persistent SQL table functions with fixed scalar or fixed `TABLE<...>` argument types are
supported. Temporary, non-SQL, templated and value-table functions, and security clauses are
unsupported.

### JavaScript UDFs

Temporary JavaScript UDF arguments are limited to BOOL, FLOAT64, STRING, BYTES, and arrays and
STRUCTs of those types. STRUCT fields must be named by JavaScript identifiers. Return types are
limited to BOOL, FLOAT64, STRING and INT64. The default call timeout is 5 minutes, and the
allocation limit is 256 MiB per query per thread; see
[JavaScript UDF limits](../README.md#javascript-udf-limits) for configuration and the
[compatibility exceptions](../README.md#compatibility) for runtime differences.

### Python UDFs

Persistent scalar Python UDFs support BOOL, INT64, FLOAT64, STRING and BYTES arguments and
results, with explicit result types. The runtime must be `python-3.11`; `runtime_version` and
`entry_point` are required. Description metadata is supported through DDL and the Routine API.
Other argument and result types, packages, external connections, libraries, container settings,
vectorized entry points and `SAFE.` calls are unsupported. FLOAT64 results also accept Python
integers; other non-NULL results require the declared Python type.

Workers have per-call timeouts and per-process memory limits, and are discarded when their
query execution state is released. There is no shared Python state between query jobs. On Linux,
the memory limit applies to address space above the worker's startup mappings, including Python
initialization; on macOS the parent checks total resident memory every 10 ms, so short
allocations can exceed the limit between checks. The defaults and configuration are described in
[Python UDFs](../README.md#python-udfs).

### Unsupported forms

Persistent JavaScript UDFs, aggregate UDFs, conditional routine updates, `SAFE.` UDF calls,
SQL UDF options other than description, JavaScript UDF options, the `library` option, and views that call
temporary SQL UDFs are unsupported.
Subquery bodies do not support volatile arguments. Queries with TEMP function declarations do
not support dry runs or destination tables.

## Scripts and transactions

Script dry runs validate `SELECT`, `INSERT`, `UPDATE`, `DELETE`, `MERGE` and `TRUNCATE TABLE`
through the end of the script or until a stopping statement. Validation stops after
[`CALL`](#stored-procedures) or supported DDL, or before
`IF`, `FOR` or `WHILE`. For `EXECUTE IMMEDIATE`, validation stops after checking the SQL
expression and `USING` arguments without evaluating them. Leading `DECLARE` statements can
precede `SELECT` and `EXECUTE IMMEDIATE`; `DEFAULT` expressions are checked without evaluation,
and `INTO` targets must be declared there. Other uses of `DECLARE` and dry runs of
`CREATE TEMP TABLE` are unsupported.
Assignments to system variables other than `@@dataset_id` and `@@dataset_project_id`
are unsupported.
An `EXCEPTION` clause never handles an error that the emulator reports as unsupported.

Transaction modes, SQL UDF declarations inside transactions, writes to multiple projects (or
both permanent and temporary tables), and committing after a handled error are unsupported.
Roll back a failed transaction: it cannot preserve statements before the error for a later commit.

## Stored procedures

`ANY TYPE` arguments, non-SQL procedures, and options other than `strict_mode` and
`description` are unsupported.

Inside procedures, including their dynamic SQL, system variable reads are limited to
`@@dataset_id`, `@@dataset_project_id`, `@@project_id`, `@@time_zone` and `@@error.message`;
assignments are limited to `@@dataset_id` and `@@dataset_project_id`.
`EXECUTE IMMEDIATE` cannot execute a `CALL`. A `CALL` dry run checks the procedure's signature
but does not analyze its body.
`CALL` queries do not support destination tables.

## Encryption keysets

`KEYS.NEW_KEYSET` rejects FPE_FF1 key generation as unsupported. Its missing metadata,
malformed JSON and missing metadata fields report BigQuery's validation errors.

## Approximate aggregates

`APPROX_TOP_SUM` computes exact sums, collecting the input rows before grouping them, so its memory
use grows with the input size rather than with the requested number of results.

`KLL_QUANTILES` sketches keep up to `64 * precision` items per compaction level, more than
BigQuery's sketches retain, so they grow larger and their approximate quantiles can differ from
BigQuery's for the same input. BigQuery reads and merges them; their bytes differ from those it
writes ([KLL sketches](representations.md#kll-sketches)). At the default precision a level holds up to
64,000 values, so a sketch and each group's aggregation state can reach hundreds of KB per level;
queries with many groups use correspondingly more memory.

## Differential privacy

`SELECT WITH DIFFERENTIAL_PRIVACY` adds noise and removes small groups with Google's differential
privacy library, as GoogleSQL's reference implementation does. It computes `AVG`, `COUNT` and
`SUM`; `PERCENTILE_CONT` is unsupported.
Privacy parameters and contribution bounds must be literals, as BigQuery requires.

## Result schemas and values

Tables written by another DuckDB client may contain types BigQuery does not have:

- A DECIMAL that fits NUMERIC reads as NUMERIC; TIMESTAMP_NS reads as DATETIME truncated to
  microseconds; fixed-size arrays read as REPEATED.
- ENUM, UUID, BIT, MAP and UNION read as STRING in DuckDB's text form.
- UBIGINT, HUGEINT, UHUGEINT and DECIMAL types that do not fit NUMERIC read as BIGNUMERIC,
  including inside arrays and structs. Tables containing these types are read-only through the
  emulator: DML, streaming writes and jobs that retain the destination's schema are unsupported.
  Copy the table with `CREATE TABLE COPY` or a copy job to obtain writable emulator storage;
  `WRITE_TRUNCATE` can also replace it.
- Unmarked BIGNUM columns and nested fields are unsupported. The emulator reserves type aliases
  beginning with `bq_bignumeric_` for its scaled BIGNUMERIC storage.
- Numeric column metadata that disagrees with the actual DuckDB type is rejected.

Conversely, the emulator's BIGNUMERIC columns store integers in units of 10^-38 under
`bq_bignumeric_` type aliases. Other DuckDB clients, such as the DuckDB CLI, show those integers,
and their ordinary numeric operations do not implement BIGNUMERIC semantics; use the emulator to
read or update those values.

Duplicate result column names are compared without case. Without a destination table, a second
occurrence gains `_1`, as in BigQuery. Names repeated more than twice, or collisions with renamed
columns, are rejected because BigQuery's naming is unverified. In `SELECT AS STRUCT` and
`SELECT AS VALUE` results, the second occurrence uses its position, such as `_field_2`; further
repetitions and collisions with positional names are rejected.

REST timestamps use epoch seconds, or epoch microseconds with `formatOptions.useInt64Timestamp`,
including `RANGE<TIMESTAMP>` bounds. Seconds use Java's FLOAT64 notation, such as
`1.57793424525E9`; range bounds have six fractional digits. See the
[README](../README.md#compatibility) for the ignored `timestampOutputFormat` option.

The `SAFE.` prefix is unsupported on volatile functions.

Transcendental functions, such as SIN and EXP, and GEOGRAPHY measurements, such as ST_AREA, use
the platform's math library, so their FLOAT64 results can differ from BigQuery's in the last bits,
such as on macOS.

## Graphs

Graph DDL rejects:

- Keys of type FLOAT64, BIGNUMERIC, INTERVAL, RANGE, GEOGRAPHY, JSON, ARRAY or STRUCT, and keys
  other than columns.
- Property options and computed properties that call user-defined functions or read query
  parameters, system variables or named constants.
- Materialized and value-table views as element tables, and graph options.
- For graphs backed only by tables, edges whose endpoint nodes do not exist when the graph is
  created.

Ordinary SQL views can back node and edge tables with explicit keys. Queries use the current
view definition, not a copy taken when the graph was created. Graph queries cannot use views
that read external tables or tables with required partition filters.

`GRAPH_EXPAND` requires literal arguments. It supports `AGG` over graph measures in
both flattened and nested results. Other graph query forms do not support reading measures.

Named per-row `CALL` and `OPTIONAL CALL` require a persistent SQL table function with fixed
scalar arguments. Its body cannot read external tables or tables with required partition filters.
`CALL PER()` follows the [SQL table function limits](#table-functions).

`GRAPH_TABLE` and GQL queries reject:

- Repetition bounds that are not literals.
- SQL/PGQ's `COLUMNS` clause.
- Graph element and path comparisons other than `=` and `!=` (`<>`).
- `TO_JSON` of graph values inside a `STRUCT`.
- Graph values in aggregate or analytic functions other than `COUNT`, `ANY_VALUE`, `MIN_BY`,
  `MAX_BY`, `ARRAY_AGG`, `ARRAY_CONCAT_AGG`, `FIRST_VALUE`, `LAST_VALUE`, `NTH_VALUE`, `LAG` and `LEAD`.
- Horizontal aggregates other than `SUM`, `AVG`, `MIN`, `MAX`, `COUNT`, `COUNTIF`, `ANY_VALUE`,
  `ARRAY_AGG`, `ARRAY_CONCAT_AGG`, `STRING_AGG`, `LOGICAL_AND`, `LOGICAL_OR`, `BIT_AND`, `BIT_OR`
  and `BIT_XOR`; horizontal aggregates with collation; and `ORDER BY` or `LIMIT` on horizontal
  aggregates other than `ARRAY_AGG`, `ARRAY_CONCAT_AGG` and `STRING_AGG`.
- Calls of `SAME` and `ALL_DIFFERENT` that mix nodes and edges.

`ANY CHEAPEST` can raise errors for invalid edge costs or overflowing path costs in some queries
whose results do not depend on which path is chosen. A plain `COUNT(*)` over one unfiltered,
flat `MATCH` pattern does not evaluate costs.
