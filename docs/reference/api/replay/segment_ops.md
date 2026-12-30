# SegmentOps

`SegmentOps` provides utilities for manipulating binary log segments: merging, splitting, exporting, filtering, and recompressing.

```cpp
class SegmentOps
{
public:
  using ProgressCallback = std::function<void(uint64_t current, uint64_t total)>;

  // Merge
  static MergeResult merge(const std::vector<std::filesystem::path>& input_paths,
                           const MergeConfig& config);
  static MergeResult merge(const std::vector<std::filesystem::path>& input_paths,
                           const MergeConfig& config, ProgressCallback progress);
  static MergeResult mergeDirectory(const std::filesystem::path& input_dir,
                                    const MergeConfig& config);

  // Split
  static SplitResult split(const std::filesystem::path& input_path,
                           const SplitConfig& config);
  static SplitResult split(const std::filesystem::path& input_path,
                           const SplitConfig& config, ProgressCallback progress);
  static SplitResult splitDirectory(const std::filesystem::path& input_dir,
                                    const SplitConfig& config);

  // Export
  static ExportResult exportData(const std::filesystem::path& input_path,
                                 const ExportConfig& config);
  static ExportResult exportData(const std::filesystem::path& input_path,
                                 const ExportConfig& config, ProgressCallback progress);
  static ExportResult exportDirectory(const std::filesystem::path& input_dir,
                                      const ExportConfig& config);

  // Other operations
  static bool recompress(const std::filesystem::path& input_path,
                         const std::filesystem::path& output_path,
                         CompressionType new_compression,
                         std::string* error = nullptr);

  static uint64_t filter(const std::filesystem::path& input_path,
                         const std::filesystem::path& output_path,
                         const std::function<bool(const ReplayEvent&)>& predicate,
                         const WriterConfig& output_config,
                         std::string* error = nullptr);

  static uint64_t extractSymbols(const std::filesystem::path& input_path,
                                 const std::filesystem::path& output_path,
                                 const std::set<uint32_t>& symbols,
                                 const WriterConfig& config,
                                 std::string* error = nullptr);

  static uint64_t extractTimeRange(const std::filesystem::path& input_path,
                                   const std::filesystem::path& output_path,
                                   int64_t from_ns, int64_t to_ns,
                                   const WriterConfig& config,
                                   RangeExtractStats* stats = nullptr,
                                   std::string* error = nullptr);
};
```

## The output file

An operation writes its result to a temporary file in the directory of the output and renames it
over the output when it is complete.

* The output of an operation that writes a segment may be its own input, or one of the inputs of a
  merge. It does not matter how the path is spelled. A text export (`CSV`, `JSON`, `JSONLines`)
  refuses such an output.
* After a failure, or an exception from a predicate or a progress callback, a file that was at the
  output is as it was and the temporary file is gone.
* An operation that selects no event writes no segment, and one at the output stays. A text export
  still writes its file, with the CSV header or an empty JSON array.
* A symbolic link at the output stays a link and its target is replaced. A replaced file keeps its
  permission bits.
* An output that is not a regular file (a pipe, a device, `/dev/stdout`) is written directly. A
  failure is reported, but what was written before it cannot be taken back.
* Missing output directories are created, except by a text export. An output path without a
  directory is in the current one.

## `metadata.json`

A segment written to another directory takes the `metadata.json` of its input directory with it:
the exchange, the scales, and the names of the symbols the segment holds. The counts and the time
range are those of the events written. Text that differs between the input directories is left out,
and a `metadata.json` that is already at the output is extended.

None is written, and one at the output stays as it is, when

- an input directory has none, or the inputs are of different exchanges, kinds of instrument or
  scales;
- the output directory holds other segments and no `metadata.json`. A list without their symbols
  would make `MergedTapeReader` leave their events out.

The log says why, except when no input directory has one. With a `metadata` in the `WriterConfig`
that is what the file is written from, and the ones of the inputs are not read. When the files give
one symbol id to two instruments, an event of that symbol cannot be written, and the operation fails
with an error that names the symbol.

## Inputs that are damaged

An input is read whole when every record and block of it could be decoded and matched its checksum.
Where the events go to another segment, a record of a type this build does not know counts as well,
because the copy would lack it. The tail of a segment that is still being written, cut short at the
end of the file, is a normal end, and a damaged index does not matter when the data is intact.

| Operation | An input that cannot be opened or read whole |
|-----------|----------------------------------------------|
| `recompress`, `filter`, `extractSymbols`, `extractTimeRange` | Returns `false` or `0`, `error` names the input, nothing is written. `extractTimeRange` counts only the part of the file it reads. |
| `split`, `exportData` | `success` is `false`, `errors` names the input, the counts are 0, nothing is written. |
| `splitDirectory` | As `split` for that segment; the parts of the other segments are written. If one of those parts has the name of the segment that was not split, nothing is written. |
| `merge`, `mergeDirectory`, `exportDirectory` | Listed in `errors`, `success` is `false`. One that cannot be opened is skipped (`Cannot open: <path>`), a damaged one gives the events that could be read. The partial result is written only when no file is at the output; otherwise that file stays, `errors` says so, and the event and byte counts are 0. |

`mergeDirectory`, `splitDirectory` and `exportDirectory` need at least one segment in the directory.
Without one, or when the directory is not there, `success` is `false`, `errors` says so and nothing is
written.

A write that fails, also one that shows only when the file is closed, is a failure of the operation:
an error that names the output and counts of 0.

## Merge

Combines multiple segments into a single file, optionally sorting by timestamp.

```cpp
struct MergeConfig
{
  std::filesystem::path output_dir;
  std::string output_name;    // ".lrvx" is added when it has no extension of a segment
  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};  // 1000
  CompressionType compression{CompressionType::None};
  bool preserve_timestamps{true};  // Not read: timestamps are always kept
  bool sort_by_timestamp{true};
  uint64_t max_output_size{0};     // Not read: the output has no limit
};

struct MergeResult
{
  bool success{false};
  std::filesystem::path output_path;  // Empty when no file was written
  uint32_t segments_merged{0};        // Inputs that were read whole
  uint64_t events_written{0};
  uint64_t bytes_written{0};          // Size of the output file
  std::vector<std::string> errors;
};
```

### Usage

```cpp
MergeConfig config{
    .output_dir = "/data/merged",
    .output_name = "combined",
    .compression = CompressionType::LZ4
};

auto result = SegmentOps::mergeDirectory("/data/segments", config);
```

## Split

Divides a segment into multiple files by time, event count, size, or symbol.

```cpp
enum class SplitMode
{
  ByTime,        // Split at time boundaries
  ByEventCount,  // Split after N events
  BySize,        // Split at size threshold
  BySymbol,      // One file per symbol
};

struct SplitConfig
{
  std::filesystem::path output_dir;
  SplitMode mode{SplitMode::ByTime};

  // 0 in any of the three is its default. A negative interval is an error.
  int64_t time_interval_ns{3600LL * 1000000000LL};  // 1 hour
  uint64_t events_per_file{1000000};
  uint64_t bytes_per_file{256ull << 20};            // 256 MB

  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};   // 1000
  CompressionType compression{CompressionType::None};
};

struct SplitResult
{
  bool success{false};
  std::vector<std::filesystem::path> output_paths;
  uint32_t segments_created{0};
  uint64_t events_written{0};
  std::vector<std::string> errors;
};
```

### Usage

```cpp
SplitConfig config{
    .output_dir = "/data/hourly",
    .mode = SplitMode::ByTime,
    .time_interval_ns = 3600LL * 1000000000LL
};

auto result = SegmentOps::split("/data/large.lrvx", config);
```

The parts are put in place together, when all of them are written. A name that an earlier part of
the same call has gets `_2`, `_3`, ... before the extension: `20240101_000000.lrvx`,
`20240101_000000_2.lrvx`. That happens when an event goes back to an earlier interval, when
intervals are shorter than a second, and when `splitDirectory` splits several segments.

A file that is there already is replaced when it is one of the inputs or the same part from an
earlier call, so the same call can be repeated. Any other file under the name of a part, for example
a part of another recording, is an error, and nothing is written.

## Export

Converts binary logs to human-readable formats.

```cpp
enum class ExportFormat
{
  CSV,
  JSON,
  JSONLines,
  Binary,  // Copy with optional filtering
};

struct ExportConfig
{
  std::filesystem::path output_path;
  ExportFormat format{ExportFormat::CSV};

  // Filtering
  std::optional<int64_t> from_ts;
  std::optional<int64_t> to_ts;
  std::set<uint32_t> symbols;
  bool trades_only{false};
  bool books_only{false};

  // CSV options
  char delimiter{','};
  bool include_header{true};

  // JSON options
  bool pretty_print{false};
  int indent{2};

  // Binary format options (for ExportFormat::Binary)
  CompressionType compression{CompressionType::None};
  bool create_index{true};
  uint16_t index_interval{kDefaultIndexInterval};  // 1000
};

struct ExportResult
{
  bool success{false};
  std::filesystem::path output_path;
  uint64_t events_exported{0};
  uint64_t bytes_written{0};          // Size of the output file
  std::vector<std::string> errors;
};
```

### Usage

```cpp
ExportConfig config{
    .output_path = "/data/trades.csv",
    .format = ExportFormat::CSV,
    .trades_only = true
};

auto result = SegmentOps::exportData("/data/market.lrvx", config);
```

In the text formats prices and quantities are the raw integers of the tape: divide them by `1e8`
to get the decimal value. The CSV columns are `type`, `timestamp_ns`, `symbol_id`, `price`, `qty`,
`side` (0 is buy, 1 is sell), `trade_id`, `bid_count` and `ask_count`. For a book the export has the
number of its levels and not the levels.

`exportDirectory` with `ExportFormat::Binary` writes one segment with the events of all the segments
that pass the filters, in the order of time. When none does, `success` is `true`, the counts are 0
and nothing is written.

## Other Operations

### Recompress

Change compression of an existing segment:

```cpp
SegmentOps::recompress("/data/uncompressed.lrvx",
                       "/data/compressed.lrvx",
                       CompressionType::LZ4);
```

`filter`, `extractSymbols` and `extractTimeRange` write to `output_dir` / `output_filename` of their
`WriterConfig`; the `output_path` argument does not choose the file. Without an `output_filename`
the writer names its files in `output_dir` and rotates them as it goes, and the ones it has closed
stay after a failure. A file named `output_filename` is written over, whatever `replace_existing`
says.

All four take an optional `error`. It is empty when the operation ran, so a count of 0 with an empty
`error` means that nothing matched.

### Filter

Apply custom predicate to filter events:

```cpp
WriterConfig writer_config{.output_dir = "/data/filtered", .output_filename = "trades.lrvx"};

auto count = SegmentOps::filter(
    "/data/input.lrvx",
    "/data/filtered/trades.lrvx",
    [](const ReplayEvent& e) { return e.type == EventType::Trade; },
    writer_config);
```

### Extract Symbols

Extract events for specific symbol IDs:

```cpp
WriterConfig writer_config{.output_dir = "/data/extracted", .output_filename = "btc_eth.lrvx"};

auto count = SegmentOps::extractSymbols(
    "/data/input.lrvx",
    "/data/extracted/btc_eth.lrvx",
    {1, 2},  // Symbol IDs
    writer_config);
```

### Extract Time Range

Extract events within a time window:

```cpp
WriterConfig writer_config{.output_dir = "/data/extracted", .output_filename = "morning.lrvx"};

auto count = SegmentOps::extractTimeRange(
    "/data/input.lrvx",
    "/data/extracted/morning.lrvx",
    start_ns, end_ns,
    writer_config);
```

## Convenience Functions

```cpp
// Quick merge all segments in directory
auto result = replay::quickMerge("/data/segments", "/data/merged");

// Quick export to CSV
auto result = replay::quickExportCSV("/data/market.lrvx", "/data/market.csv");

// Split by hour
auto result = replay::quickSplitByHour("/data/day.lrvx", "/data/hourly");
```

## Notes

* All operations support progress callbacks for monitoring long-running tasks.
* Merge with `sort_by_timestamp=true` performs k-way merge sort.
* Export formats support filtering by time, symbols, and event type.
* Compression can be changed during any operation.
* `SplitMode::BySymbol` creates exactly one output file per unique symbol ID.
