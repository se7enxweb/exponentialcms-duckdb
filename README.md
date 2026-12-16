# exponentialcms: Exponential content in DuckDB

[![CI](https://github.com/se7enxweb/exponentialcms-duckdb/actions/workflows/ci.yml/badge.svg)](https://github.com/se7enxweb/exponentialcms-duckdb/actions/workflows/ci.yml) [![License: MIT OR LGPL-2.1-or-later OR GPL-2.0-or-later](https://img.shields.io/badge/license-MIT%20OR%20LGPL--2.1--or--later%20OR%20GPL--2.0--or--later-blue)](LICENSING.md)

A DuckDB extension that reads the content REST API of an [Exponential](https://github.com/se7enxweb/exponential)
site (`/api/content/v1`, the core contract) with SQL: the content tree, search, single content, URL aliases and the
content classes, as table functions. Join content with Parquet files, export it to CSV, count what changed since
last week, all from `duckdb`.

```sql
LOAD exponentialcms;

SELECT location_id, class_identifier, name, modified
FROM exp_children('https://demo.exponential.earth', 2)
ORDER BY priority;
```

HTTPS goes through DuckDB's own HTTP client (the `httpfs` extension, loaded automatically where autoloading is on;
otherwise `INSTALL httpfs; LOAD httpfs;`). Builds exist for DuckDB **v2.0.1** and **v2.0.0** on Linux (amd64,
arm64), macOS (arm64, amd64) and Windows (amd64).

## Install

Until the extension is in the DuckDB community repository, load a binary of the
[GitHub release](https://github.com/se7enxweb/exponentialcms-duckdb/releases) that matches your DuckDB version and
platform (`duckdb -unsigned`, or `SET allow_unsigned_extensions = true` before starting):

```sh
gunzip exponentialcms-v2.0.1-extension-linux_amd64.duckdb_extension.gz
duckdb -unsigned -c "LOAD './exponentialcms-v2.0.1-extension-linux_amd64.duckdb_extension'; SELECT count(*) FROM exp_children('https://demo.exponential.earth', 2);"
```

Once accepted there, it is `INSTALL exponentialcms FROM community; LOAD exponentialcms;`.

## Functions

The first argument of every function is the address of the site: `https://www.example.com`, or the API base itself
(`https://www.example.com/api/content/v1`).

| Function | Answers | API route |
|---|---|---|
| `exp_children(base_url, location_id [, depth])` | the content below a location (depth 1 to 10, default 1) | `GET /locations/{id}/children` |
| `exp_search(base_url, query)` | the hits of the site's search engine | `GET /search` |
| `exp_content(base_url, content_id)` | one content (no row when it does not exist) | `GET /content/{id}` |
| `exp_resolve(base_url, url_alias)` | the content at a URL alias, `/` for the root (no row when unknown) | `GET /resolve` |
| `exp_classes(base_url)` | the content classes and their fields (signed-in only) | `GET /classes` |

Named parameters:

| Parameter | Functions | Meaning |
|---|---|---|
| `depth := 2` | `exp_children` | how deep below the location |
| `class := 'article'` | `exp_children`, `exp_search` | only these classes (comma separated) |
| `lang := 'ger-DE'` | all but `exp_classes` | the translation to read |
| `sort := 'MODIFIED'`, `direction := 'DESC'` | `exp_children` | `PATH`, `PUBLISHED`, `MODIFIED`, `SECTION`, `DEPTH`, `CLASS_IDENTIFIER`, `CLASS_NAME`, `PRIORITY`, `NAME`, `NODE_ID` |
| `parent := 60` | `exp_search` | only below this location |
| `image_aliases := 'small,large'` | all but `exp_classes` | the image variations each image field lists |
| `page_size := 50` | `exp_children`, `exp_search` | items per request (the site caps it at its MaxLimit) |
| `max_rows := 1000` | `exp_children`, `exp_search` | stop reading after this many rows |
| `flatten := true` | all but `exp_classes` | one typed column per content field, next to `fields` |

### Columns

Content rows (`exp_children`, `exp_search`, `exp_content`, `exp_resolve`):

| Column | Type | Column | Type |
|---|---|---|---|
| `id` | BIGINT | `owner_id`, `section_id` | BIGINT |
| `remote_id` | VARCHAR | `main_location_id`, `location_id`, `parent_location_id` | BIGINT |
| `class_identifier`, `class_name` | VARCHAR | `depth`, `priority` | INTEGER |
| `name` | VARCHAR | `path_string`, `url_alias` | VARCHAR |
| `language`, `main_language` | VARCHAR | `hidden`, `invisible` | BOOLEAN |
| `languages` | VARCHAR[] | `url`, `href` | VARCHAR |
| `published`, `modified` | TIMESTAMPTZ | `fields` | JSON |

`exp_classes`: `identifier`, `name`, `description`, `container`, `field_count`,
`fields` (`STRUCT(identifier, name, datatype, required, translatable, searchable)[]`), `items_href`.

### Flattened fields

`flatten := true` adds one column per field of the class (`class :=` names exactly one class for `exp_children` and
`exp_search`; `exp_content` and `exp_resolve` take the class of the content). The column is named like the field; a
field whose name is already a column (`name`, `url` ...) becomes `field_<name>`.

- **Signed in** (the schema is readable), the types come from the class definition: `ezstring`, `eztext`,
  `ezemail`, `ezisbn`, `ezidentifier` as VARCHAR, `ezinteger` as BIGINT, `ezfloat` as DOUBLE, `ezboolean` as BOOLEAN,
  `ezdate` and `ezdatetime` as TIMESTAMPTZ, every other datatype (rich text, images, relations ...) as JSON.
- **Anonymous**, they are inferred from the fields of the first item: strings as VARCHAR, whole numbers as BIGINT,
  other numbers as DOUBLE, true/false as BOOLEAN, objects, lists and nulls as JSON.

## Signing in: secrets

Without a secret the requests run as the anonymous user of the site. A personal API key (`expk_...`, scope `read`)
or an OAuth2 access token signs in, as a DuckDB secret of the type `exponential`:

```sql
CREATE SECRET my_site (
    TYPE exponential,
    TOKEN 'expk_...',                       -- or API_KEY 'expk_...'
    SCOPE 'https://www.example.com'         -- or BASE_URL 'https://www.example.com'
);

SELECT identifier, field_count FROM exp_classes('https://www.example.com');
```

The token goes out as `Authorization: Bearer ...` to the addresses inside the scope only, and DuckDB redacts it in
`duckdb_secrets()`. `CREATE PERSISTENT SECRET` keeps it across sessions (in DuckDB's secret directory).

## Pushdown and paging

The API filters and pages on the server; the functions move as much of a query there as it can answer:

- **Projection**: only the columns a query uses are converted.
- **Filters**: `class_identifier = 'x'` and `class_identifier IN ('x', 'y')` become `class=` (children, search);
  `language = 'x'` becomes `lang=`; `parent_location_id = n` becomes `parentLocationId=` (search);
  `modified >= t` and `modified > t` read the children sorted by `MODIFIED DESC` and stop at the first older item
  (when no `sort :=` is given). DuckDB still applies every filter to every row, so a pushed filter only saves
  requests, it never changes a result.
- **Paging**: the scan reads one page at a time and follows `nextCursor`, so `LIMIT 10` reads one page, not the whole
  tree. `max_rows :=` caps the rows read.
- HTTP 429 is retried after the back-off of DuckDB's HTTP client; errors come back as the problem details of the
  site (`Forbidden [forbidden]: The schema is readable for signed-in requests only ...`).

## Examples

`examples/demo.sql` runs against the public demo site in every CI run; the output of the last run of `main` is in
the job summary of the [CI workflow](https://github.com/se7enxweb/exponentialcms-duckdb/actions/workflows/ci.yml),
and each release carries it as `demo-output.md`.

```sql
-- Articles below a page, newest first (class pushed into the request)
SELECT id, name, url_alias
FROM exp_children('https://demo.exponential.earth', 97, depth := 3)
WHERE class_identifier = 'ng_article'
ORDER BY modified DESC
LIMIT 5;

-- Search hits by class
SELECT class_identifier, count(*) AS hits
FROM exp_search('https://demo.exponential.earth', 'healthy')
GROUP BY ALL ORDER BY hits DESC;

-- Export a section of the tree
COPY (SELECT * FROM exp_children('https://www.example.com', 2, depth := 3)) TO 'tree.parquet';
```

## Build and test

```sh
git clone --recurse-submodules https://github.com/se7enxweb/exponentialcms-duckdb
cd exponentialcms-duckdb
GEN=ninja make release                       # build/release/duckdb with the extension linked in
python3 test/mock/server.py --port 8765 &    # the mock API of the tests
EXP_MOCK_URL=http://127.0.0.1:8765 make test
```

Without `EXP_MOCK_URL` the tests that need the mock are skipped. The mock (`test/mock/server.py`, Python standard
library only) answers like a site: pages with cursors, problem details, the schema for the token `expk_test` only.

## Other clients

The other clients of the Exponential headless contract are listed in
[eZpedia](https://ezpedia.exponential.earth/en/exp/headless).

## License

MIT OR LGPL-2.1-or-later OR GPL-2.0-or-later, at your choice; see [LICENSING.md](LICENSING.md). yyjson
(`third_party/yyjson`, MIT) parses the JSON answers.
