import shutil

given_tape("data", symbols=(1, 2))
given_tape("five_hours", step=30 * 10**9)
for folder, name in (("five_hours", "large_file"), ("data", "data"), ("data", "uncompressed"),
                     ("data", "all_data"), ("data", "in")):
    shutil.copy(lrvx.DataReader(folder).segment_files()[0], f"{name}.lrvx")
for i, start in enumerate((T0, T0 + 600 * 10**9), 1):
    writer = lrvx.DataWriter(f"part{i}")
    for step in range(10):
        ts = start + step * 10**9
        writer.write_trade(ts, ts, 100.0, 1.0, step, 1, 0)
    writer.close()
    shutil.copy(lrvx.DataReader(f"part{i}").segment_files()[0], f"seg{i}.lrvx")
shutil.copytree("data", "raw_data")
start, end = T0, T0 + 60 * 10**9 - 1


def events(folder):
    return lrvx.DataReader(folder).count()


def merged():
    assert result["success"] and result["segments_merged"] == 2 and events("merged") == 20


def folder_merged():
    assert result["success"] and events("merged_data") == 2400


def was_split():
    assert result["success"] and events("split") == 1200
    assert result["segments_created"] == len(result["output_paths"]) == 6


def was_exported():
    assert result["success"] and result["events_exported"] == 2400
    assert len(pathlib.Path("trades.csv").read_text().splitlines()) == 2401


def smaller_files():
    assert ok and count == 240 and lrvx.last_error() == ""
    size = {name: pathlib.Path(name + ".lrvx").stat().st_size
            for name in ("uncompressed", "compressed", "all_data", "btc_only", "morning")}
    assert size["compressed"] < size["uncompressed"]
    assert size["morning"] < size["btc_only"] < size["all_data"]


def damage_is_found():
    assert result["valid"] and not missing and result["trades_found"] == 1200
    absent = lrvx.validate("absent.lrvx")
    assert [i["type"] for i in absent["issues"]] == [lrvx.ISSUE_FILE_NOT_FOUND]


def all_segments_valid():
    assert result["valid_segments"] == result["total_segments"] == 1


def partitions_hold_all():
    parts = [lrvx.DataReader("data", from_ns=p["from_ns"], to_ns=p["to_ns"]).read_trades()
             for p in partitions]
    assert [len(trades) for trades in parts] == [300] * 4


AFTER = {
    'input_paths=["seg1.lrvx", "seg2.lrvx"],': merged,
    'result = lrvx.merge_dir("./raw_data", "./merged_data")': folder_merged,
    'input_path="large_file.lrvx",': was_split,
    'output_path="trades.csv",': was_exported,
    'count = lrvx.extract_time_range("data.lrvx", "morning.lrvx",': smaller_files,
    'missing = [i for i in result["issues"] if i["type"] == lrvx.ISSUE_FILE_NOT_FOUND]':
        damage_is_found,
    'result = lrvx.validate_dataset("./data")': all_segments_valid,
    "partitions = part.partition_by_time(num_partitions=4, warmup_ns=3600_000_000_000)":
        partitions_hold_all,
}
