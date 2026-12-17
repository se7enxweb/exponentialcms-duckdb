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

The same contract, generated for other platforms. The contract itself is described in the
[headless guides](https://github.com/se7enxweb/exponential/tree/main/doc/eng-us/headless) and on
[eZpedia](https://ezpedia.exponential.earth/en/exp/headless).

- **TypeScript**: typed client for browsers, Node.js and edge runtimes. `npm install @exponentialcms/client-typescript` from [npm](https://www.npmjs.com/package/@exponentialcms/client-typescript), source [exponentialcms-client-typescript](https://github.com/se7enxweb/exponentialcms-client-typescript).
- **Dart and Flutter**: client for Dart and Flutter apps on every Flutter platform. `dart pub add exponentialcms_client` from [pub.dev](https://pub.dev/packages/exponentialcms_client), source [exponentialcms-client-dart](https://github.com/se7enxweb/exponentialcms-client-dart).
- **PHP**: client for PHP applications. `composer require se7enxweb/exponentialcms-client-php` from [Packagist](https://packagist.org/packages/se7enxweb/exponentialcms-client-php), source [exponentialcms-client-php](https://github.com/se7enxweb/exponentialcms-client-php).
- **Python**: client for Python, also from PyQt and PyGObject applications. `pip install exponentialcms-client` from [PyPI](https://pypi.org/project/exponentialcms-client/), source [exponentialcms-client-python](https://github.com/se7enxweb/exponentialcms-client-python).
- **Swift and Objective-C**: Swift package for Linux and Apple platforms, with an Objective-C bridge and SwiftUI examples. `.package(url: "https://github.com/se7enxweb/exponentialcms-client-swift.git", from: "0.0.2")` from [Swift Package Index](https://swiftpackageindex.com/se7enxweb/exponentialcms-client-swift), source [exponentialcms-client-swift](https://github.com/se7enxweb/exponentialcms-client-swift).
- **.NET (C#)**: client for .NET 8 and .NET Standard 2.0 (.NET Framework 4.6.2+, Unity, MAUI). `dotnet add package ExponentialCMS.Client` from [NuGet](https://www.nuget.org/packages/ExponentialCMS.Client), source [exponentialcms-client-dotnet](https://github.com/se7enxweb/exponentialcms-client-dotnet).
- **PowerShell**: module on the .NET client for Windows PowerShell 5.1 and PowerShell 7. `Install-Module ExponentialCMS` from [PowerShell Gallery](https://www.powershellgallery.com/packages/ExponentialCMS), source [exponentialcms-powershell](https://github.com/se7enxweb/exponentialcms-powershell).
- **Rust**: async client on reqwest and Tokio, with an optional blocking feature ([docs.rs](https://docs.rs/exponentialcms-client/0.0.1/exponentialcms_client/)). `cargo add exponentialcms-client` from [crates.io](https://crates.io/crates/exponentialcms-client), source [exponentialcms-client-rust](https://github.com/se7enxweb/exponentialcms-client-rust).
- **Go**: client on the standard library's net/http. `go get github.com/se7enxweb/exponentialcms-client-go@v0.0.1` from [pkg.go.dev](https://pkg.go.dev/github.com/se7enxweb/exponentialcms-client-go), source [exponentialcms-client-go](https://github.com/se7enxweb/exponentialcms-client-go).
- **Zig**: native client on std.http.Client and std.json for Zig 0.17 and 0.16. `zig fetch --save git+https://github.com/se7enxweb/exponentialcms-client-zig#v0.0.1` from [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-zig/releases), source [exponentialcms-client-zig](https://github.com/se7enxweb/exponentialcms-client-zig).
- **WebAssembly (WASI)**: WASI 0.2 component built from the Rust client on wasi-http, for wasmtime, jco (Node.js and browsers), Spin and wasmCloud. `wkg oci pull ghcr.io/se7enxweb/exponentialcms-client-wasm:0.0.1` from [GitHub Container Registry](https://github.com/se7enxweb/exponentialcms-client-wasm/pkgs/container/exponentialcms-client-wasm), source [exponentialcms-client-wasm](https://github.com/se7enxweb/exponentialcms-client-wasm).
- **Kotlin and Java**: client for Android (API 24+) and the JVM (11+). `implementation("earth.exponential:exponentialcms-client:0.0.1")` from [Maven Central](https://central.sonatype.com/artifact/earth.exponential/exponentialcms-client), source [exponentialcms-client-kotlin](https://github.com/se7enxweb/exponentialcms-client-kotlin).
- **Java**: pure Java client for Java 11+ on java.net.http and Jackson, synchronous and CompletableFuture, with a JPMS module. `implementation("earth.exponential:exponentialcms-client-java:0.0.1")` from [Maven Central](https://central.sonatype.com/artifact/earth.exponential/exponentialcms-client-java), source [exponentialcms-client-java](https://github.com/se7enxweb/exponentialcms-client-java).
- **Ruby**: client for Ruby 3.1+ on Faraday 2. `gem install exponentialcms-client` from [RubyGems](https://rubygems.org/gems/exponentialcms-client), source [exponentialcms-client-ruby](https://github.com/se7enxweb/exponentialcms-client-ruby).
- **Elixir and Erlang**: client on Req and Finch with Telemetry events, and the module exponentialcms for Erlang and rebar3. `{:exponentialcms_client, "~> 0.0.1"}` from [Hex](https://hex.pm/packages/exponentialcms_client), source [exponentialcms-client-elixir](https://github.com/se7enxweb/exponentialcms-client-elixir).
- **Lua**: client for Lua 5.1 to 5.4 and LuaJIT, on OpenResty (lua-resty-http), LuaSocket and Neovim. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-lua/releases), source [exponentialcms-client-lua](https://github.com/se7enxweb/exponentialcms-client-lua).
- **Perl**: CPAN distribution for Perl 5.16 and later, on HTTP::Tiny, LWP or Mojo::UserAgent. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-perl/releases), source [exponentialcms-client-perl](https://github.com/se7enxweb/exponentialcms-client-perl).
- **Tcl**: package for Tcl 8.6 and 9, on the http and tls packages. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-tcl/releases), source [exponentialcms-client-tcl](https://github.com/se7enxweb/exponentialcms-client-tcl).
- **R**: R package on httr2, with content lists as data frames (tibbles when installed). From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-r/releases), source [exponentialcms-client-r](https://github.com/se7enxweb/exponentialcms-client-r).
- **Julia**: Julia package ExponentialCMS on HTTP.jl and JSON3, with typed results. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-julia/releases), source [exponentialcms-client-julia](https://github.com/se7enxweb/exponentialcms-client-julia).
- **D**: DUB package on Phobos (std.net.curl, std.json) for DMD and LDC on Linux, macOS and Windows. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-d/releases), source [exponentialcms-client-d](https://github.com/se7enxweb/exponentialcms-client-d).
- **C++/Qt**: library for KDE and other Qt 5 and Qt 6 applications, built with CMake. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-qt/releases), source [exponentialcms-client-qt](https://github.com/se7enxweb/exponentialcms-client-qt).
- **Vala/GObject**: library for GNOME applications, built with Meson. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-vala/releases), source [exponentialcms-client-vala](https://github.com/se7enxweb/exponentialcms-client-vala).
- **Haiku**: native C++ on the Network Kit, with a HaikuPorts recipe. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-haiku/releases), source [exponentialcms-client-haiku](https://github.com/se7enxweb/exponentialcms-client-haiku).
- **Amiga**: C89 library for AmigaOS 3.x with HTTPS through AmiSSL, also AmigaOS 4.x and MorphOS, as LHA archives. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-amiga/releases), source [exponentialcms-client-amiga](https://github.com/se7enxweb/exponentialcms-client-amiga).
- **C++/WinRT**: header-only client for Windows 10 1809+ desktop and packaged apps, with a vcpkg port. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-cppwinrt/releases), source [exponentialcms-client-cppwinrt](https://github.com/se7enxweb/exponentialcms-client-cppwinrt).
- **C++**: standard C++17 library on libcurl and nlohmann/json for Linux, macOS and Windows, with a CMake package, pkg-config, a vcpkg port and a Conan recipe. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-cpp/releases), source [exponentialcms-client-cpp](https://github.com/se7enxweb/exponentialcms-client-cpp).
- **C for Windows**: WinHTTP client from Windows 7 SP1 to 11, with a legacy build for Windows 2000 to Vista. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-win32/releases), source [exponentialcms-client-win32](https://github.com/se7enxweb/exponentialcms-client-win32).
- **C for DOS**: client for 32-bit DOS with DJGPP and Watt-32, TLS through Mbed TLS. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-dos/releases), source [exponentialcms-client-dos](https://github.com/se7enxweb/exponentialcms-client-dos).
- **C for POSIX and embedded systems**: libexponentialcms for Linux, the BSDs, macOS and illumos (libcurl or Mbed TLS) and for ESP-IDF, Zephyr and FreeRTOS with lwIP, with expcat and the curses reader expread; the canonical copy of the shared C core. From [GitHub releases](https://exponential.gateway.scarf.sh/exponentialcms-client-c/releases), source [exponentialcms-client-c](https://github.com/se7enxweb/exponentialcms-client-c).
- **COBOL**: batch programs on fixed-length records generated from the contract: GnuCOBOL 3.x on libexponentialcms (Linux, the BSDs, macOS, Windows) and a z/OS Enterprise COBOL set on the Client Web Enablement Toolkit (HWTHTTP, HWTJSON). From [GitHub releases](https://github.com/se7enxweb/exponentialcms-client-cobol/releases), source [exponentialcms-client-cobol](https://github.com/se7enxweb/exponentialcms-client-cobol).
- **Scala**: client for Scala 3 and 2.13 on sttp client 4 and circe, for any sttp backend (JDK HTTP client, Futures, cats-effect, ZIO). `libraryDependencies += "earth.exponential" %% "exponentialcms-client-scala" % "0.0.1"` from [Maven Central](https://central.sonatype.com/artifact/earth.exponential/exponentialcms-client-scala_3), source [exponentialcms-client-scala](https://github.com/se7enxweb/exponentialcms-client-scala).
- **Flutter example**: a reader app built on the Dart client, source [exponentialcms-example-flutter](https://github.com/se7enxweb/exponentialcms-example-flutter).
- **Swift server example**: a Vapor web server that renders a site and serves JSON for apps, built on the Swift client, source [exponential-swift-server](https://github.com/se7enxweb/exponential-swift-server).

### Tools

- **Command line and shells**: `exp`, the content tree as a file system, with an interactive shell and completion for bash, zsh and fish. `pipx install exponentialcms-cli` from [PyPI](https://pypi.org/project/exponentialcms-cli/), source [exponentialcms-cli](https://github.com/se7enxweb/exponentialcms-cli).
- **DuckDB extension** (this repo): table functions exp_children, exp_search, exp_content, exp_resolve and exp_classes, with filter pushdown, paging and secrets. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-duckdb/releases), source [exponentialcms-duckdb](https://github.com/se7enxweb/exponentialcms-duckdb).
- **PostgreSQL foreign data wrapper**: foreign tables exp_locations, exp_content and exp_search, IMPORT FOREIGN SCHEMA per content class, qual and LIMIT pushdown. From [GitHub releases](https://github.com/se7enxweb/exponentialcms-pg-fdw/releases), source [exponentialcms-pg-fdw](https://github.com/se7enxweb/exponentialcms-pg-fdw).

<img referrerpolicy="no-referrer-when-downgrade" src="https://static.scarf.sh/a.png?x-pxid=869297bb-1dda-405a-a9e2-5536a4422dde" alt="" />

## License

MIT OR LGPL-2.1-or-later OR GPL-2.0-or-later, at your choice; see [LICENSING.md](LICENSING.md). yyjson
(`third_party/yyjson`, MIT) parses the JSON answers.
