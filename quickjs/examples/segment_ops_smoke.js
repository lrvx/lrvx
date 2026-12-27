// Smoke test: segment writing, validation and the segment operations.
//
//   - new DataWriter(dir, 0, 0) passed a 0 MB segment limit, so the writer
//     rolled to a new segment before every event and left an empty first one;
//     0 means the 256 MB default, as leaving the argument out does
//   - validateSegmentFull(path) with the flags left out turned both checks
//     off; a flag left out is on, and one that is given is honoured
//   - mergeDir returns outputPath and errors beside its counts
//   - writeTrade returned undefined; it returns whether the trade was written
//   - recompressSegment, extractSymbols, extractTimeRange, exportSegment and
//     splitSegment return exact counts, may write over their input (a text
//     export refuses to), and leave an older output alone when they fail
//   - splitSegment can be repeated and writes over no part of another recording
//   - mergeSegments takes the path of a segment or of a directory
//   - metadata.json goes with the events, and files named ._* are no segments

let passed = 0;
let failed = 0;
function check(cond, msg) {
    if (cond) { passed++; console.log('  ok  ' + msg); }
    else { failed++; console.log('  FAIL  ' + msg); }
}

var root = '/tmp/lrvx-segment-ops-qjs-smoke-' + Date.now() + '-' + Math.floor(Math.random() * 1000000);
var SEC = 1000000000n;

function writeTape(dir, maxSegmentSize, stamps) {
    var w = maxSegmentSize === undefined ? new DataWriter(dir) : new DataWriter(dir, maxSegmentSize, 0);
    for (var i = 0; i < stamps.length; i++) {
        var ts = stamps[i] * SEC;
        w.writeTrade(ts, ts, 100.0 + i, 1.0, i + 1, 1, true);
    }
    w.destroy();
}

// ---- DataWriter: 0 is the default segment size ----
var zero = root + '/zero';
writeTape(zero, 0, [10n, 11n, 12n]);
var dz = lrvx.validateDataset(zero);
check(dz.totalSegments === 1, 'DataWriter(dir, 0, 0) writes one segment (got ' + dz.totalSegments + ')');
check(dz.totalEvents === 3, 'holding the three events (got ' + dz.totalEvents + ')');

var answered = new DataWriter(root + '/answered');
check(answered.writeTrade(10n * SEC, 10n * SEC, 100.0, 1.0, 1, 1, true) === true,
      'writeTrade says the trade was written');
answered.destroy();

var omitted = root + '/omitted';
writeTape(omitted, undefined, [10n, 11n, 12n]);
check(lrvx.validateDataset(omitted).totalSegments === 1, 'as new DataWriter(dir) does');

// ---- mergeDir: where it wrote, and what went wrong ----
var merged = lrvx.mergeDir(zero, root + '/merged');
check(merged.success === true && merged.segmentsMerged === 1 && merged.eventsWritten === 3,
      'mergeDir counts are what they were');
check(typeof merged.outputPath === 'string' && merged.outputPath.indexOf(root + '/merged') === 0,
      'outputPath is the segment written: ' + merged.outputPath);
check(Array.isArray(merged.errors) && merged.errors.length === 0, 'errors is an empty array');
check(lrvx.validateSegment(merged.outputPath) === true, 'and the segment at outputPath is valid');

var none = lrvx.mergeDir(root + '/no_such_dir', root + '/merged_none');
check(none.success === false && none.outputPath === '', 'nothing to merge: no outputPath');
check(none.errors.length >= 1 && typeof none.errors[0] === 'string',
      'and the reason is in errors: ' + none.errors.join(' | '));

// ---- validateSegmentFull: a flag left out is on ----
// Timestamps that go backwards are an anomaly the timestamp check counts.
var backwards = root + '/backwards';
writeTape(backwards, 16, [30n, 10n, 20n]);
var segment = lrvx.mergeDir(backwards, root + '/backwards_merged').outputPath;

var both = lrvx.validateSegmentFull(segment);
check(both.actualEventCount === 3, 'validateSegmentFull walks the three events');
check(both.timestampAnomalies > 0,
      'flags left out: timestamps are checked (anomalies ' + both.timestampAnomalies + ')');
check(lrvx.validateSegmentFull(segment, true, true).timestampAnomalies === both.timestampAnomalies,
      'true, true is the same');
check(lrvx.validateSegmentFull(segment, true, false).timestampAnomalies === 0,
      'verifyTimestamps false turns the check off');
check(lrvx.validateSegmentFull(segment, true).timestampAnomalies === both.timestampAnomalies,
      'one flag given, the other left out: still on');
check(lrvx.validateSegmentFull(segment, false, false).valid === true,
      'with both off the segment is only walked');

// ---- the segment operations ----
var CSV = 0, JSON_TEXT = 1, BINARY = 3, BY_EVENT_COUNT = 1;

// Events of a valid segment, -1 for any other file.
function events(path) {
    var v = lrvx.validateSegmentFull(path);
    return v.valid ? v.actualEventCount : -1;
}

// Six trades a second apart, symbols 1 and 2 in turn. A script cannot list a
// directory, so the path of the segment is the one mergeDir returns.
var recorded = new DataWriter(root + '/recorded');
for (var i = 0; i < 6; i++) {
    var ts = BigInt(10 + i) * SEC;
    recorded.writeTrade(ts, ts, 100.0, 1.0, i + 1, 1 + i % 2, true);
}
recorded.destroy();
var tape = lrvx.mergeDir(root + '/recorded', root + '/source').outputPath;
check(events(tape) === 6, 'the tape holds six trades');

var out = root + '/out';
check(lrvx.recompressSegment(tape, out + '/lz4.lrvx', 1) === true && events(out + '/lz4.lrvx') === 6,
      'recompressSegment to LZ4 keeps the six trades');
check(lrvx.extractSymbols(tape, out + '/symbol.lrvx', [2]) === 3 && events(out + '/symbol.lrvx') === 3,
      'extractSymbols takes three of them');
check(lrvx.extractTimeRange(tape, out + '/range.lrvx', 11n * SEC, 14n * SEC) === 4 &&
      events(out + '/range.lrvx') === 4, 'extractTimeRange takes both ends');

var csv = lrvx.exportSegment(tape, out + '/all.csv', CSV);
check(csv.success === true && csv.eventsExported === 6 && csv.bytesWritten > 0,
      'exportSegment writes every event as CSV');
var some = lrvx.exportSegment(tape, out + '/some.csv', CSV, 11n * SEC, 14n * SEC, [1]);
var text = 'type,timestamp_ns,symbol_id,price,qty,side,trade_id,bid_count,ask_count\n' +
           'trade,12000000000,1,10000000000,100000000,1,3,0,0\n' +
           'trade,14000000000,1,10000000000,100000000,1,5,0,0\n';
check(some.success === true && some.eventsExported === 2 && some.bytesWritten === text.length,
      'with a range and symbols: two events, ' + some.bytesWritten + ' bytes');
var binary = lrvx.exportSegment(tape, out + '/binary.lrvx', BINARY, 0, 0, [2]);
check(binary.success === true && binary.eventsExported === 3 && events(out + '/binary.lrvx') === 3,
      'and as a segment');

var parts = lrvx.splitSegment(tape, root + '/parts', BY_EVENT_COUNT, 0, 4);
check(parts.success === true && parts.segmentsCreated === 2 && parts.eventsWritten === 6,
      'splitSegment four events a file: two files, six events');
check(events(root + '/parts/segment_000000.lrvx') === 4 &&
      events(root + '/parts/segment_000001.lrvx') === 2, 'four in the first, two in the second');
var joined = lrvx.mergeDir(root + '/parts', root + '/joined');
check(joined.success === true && joined.segmentsMerged === 2 && joined.eventsWritten === 6 &&
      events(joined.outputPath) === 6, 'mergeDir puts them together again');

// ---- the output is the input ----
var own = root + '/own/tape.lrvx';
function again() { lrvx.recompressSegment(tape, own, 0); }

again();
check(lrvx.recompressSegment(own, own, 1) === true && events(own) === 6, 'recompressSegment in place');
again();
check(lrvx.extractSymbols(own, own, [1]) === 3 && events(own) === 3, 'extractSymbols in place');
again();
check(lrvx.extractTimeRange(own, own, 12n * SEC, 13n * SEC) === 2 && events(own) === 2,
      'extractTimeRange in place');
again();
binary = lrvx.exportSegment(own, own, BINARY, 0, 0, [2]);
check(binary.success === true && binary.eventsExported === 3 && events(own) === 3,
      'exportSegment as a segment in place');
again();
[CSV, JSON_TEXT].forEach(function(format) {
    var refused = lrvx.exportSegment(own, own, format);
    check(refused.success === false && refused.eventsExported === 0 && refused.bytesWritten === 0,
          'a text export over its input is refused');
    check(lrvx.lastError().indexOf(own) >= 0, 'and lastError() names the file: ' + lrvx.lastError());
    check(events(own) === 6, 'which keeps its six trades');
});

// ---- an input that cannot be read ----
// A script has no way to damage a segment, so this one is text all through.
var bad = root + '/bad/text.lrvx';
lrvx.recompressSegment(tape, root + '/bad/a_tape.lrvx', 0);
lrvx.exportSegment(tape, bad, CSV);
function refuses(what, result) {
    check(result === true, what + ' of an unreadable input fails');
    check(lrvx.lastError().indexOf(bad) >= 0, 'and lastError() names it: ' + lrvx.lastError());
    check(events(own) === 6, 'the older output is as it was');
}
refuses('recompressSegment', lrvx.recompressSegment(bad, own, 1) === false);
refuses('extractSymbols', lrvx.extractSymbols(bad, own, [1]) === 0);
refuses('extractTimeRange', lrvx.extractTimeRange(bad, own, 0, 100n * SEC) === 0);
[CSV, BINARY].forEach(function(format) {
    var r = lrvx.exportSegment(bad, own, format);
    refuses('exportSegment', r.success === false && r.eventsExported === 0 && r.bytesWritten === 0);
});
var split = lrvx.splitSegment(bad, root + '/own', BY_EVENT_COUNT, 0, 1);
refuses('splitSegment',
        split.success === false && split.segmentsCreated === 0 && split.eventsWritten === 0);

var short = lrvx.mergeDir(root + '/bad', root + '/short');
check(short.success === false && short.segmentsMerged === 1 && short.eventsWritten === 6 &&
      events(short.outputPath) === 6, 'mergeDir writes the segment it could read');
check(short.errors.length === 1 && short.errors[0].indexOf(bad) >= 0,
      'and lists the other: ' + short.errors.join(' | '));

// ---- the same split again ----
var BY_TIME = 0, BY_SIZE = 2, BY_SYMBOL = 3;
var START = 1700000000n * SEC;  // 2023-11-14 22:13:20 UTC

// Six trades twenty minutes apart, the first three before 23:00, symbols 1
// and 2 in turn, as one segment at root/name/tape.lrvx.
function hours(name, qty, firstId) {
    var w = new DataWriter(root + '/' + name + '_recorded');
    for (var i = 0; i < 6; i++) {
        var ts = START + BigInt(i) * 1200n * SEC;
        w.writeTrade(ts, ts, 100.0, qty, firstId + i, 1 + i % 2, true);
    }
    w.destroy();
    var file = root + '/' + name + '/tape.lrvx';
    check(lrvx.mergeSegments(root + '/' + name + '_recorded', file) === true && events(file) === 6,
          'the segment ' + name + ' has six trades');
    return file;
}
var first = hours('first', 1.0, 1);
var second = hours('second', 2.0, 1);
var third = hours('third', 1.0, 7);

function splits(result, segments) {
    return result.success === true && result.segmentsCreated === segments &&
           result.eventsWritten === 6;
}
function refused(result) {
    return result.success === false && result.segmentsCreated === 0 && result.eventsWritten === 0;
}

[
    { name: 'by_time', args: [BY_TIME], files: ['20231114_220000', '20231114_230000'], held: [3, 3] },
    { name: 'by_count', args: [BY_EVENT_COUNT, 0, 4], files: ['segment_000000', 'segment_000001'],
      held: [4, 2] },
    { name: 'by_size', args: [BY_SIZE], files: ['segment_000000'], held: [6] },
    { name: 'by_symbol', args: [BY_SYMBOL], files: ['symbol_1', 'symbol_2'], held: [3, 3] },
].forEach(function(c) {
    var dir = root + '/again_' + c.name;
    function split(file) { return lrvx.splitSegment.apply(lrvx, [file, dir].concat(c.args)); }
    function held() {
        return lrvx.validateDataset(dir).totalSegments === c.files.length &&
               c.files.every(function(f, i) { return events(dir + '/' + f + '.lrvx') === c.held[i]; });
    }
    for (var i = 0; i < 3; i++) {
        check(splits(split(first), c.files.length) && held(), c.name + ', call ' + (i + 1));
    }
    check(refused(split(second)), c.name + ' of another recording is refused');
    var expected = 'lrvx_segment_split: ' + c.files.map(function(f) {
        return 'Cannot write output file: ' + dir + '/' + f +
               '.lrvx: there is another file of this name';
    }).join('; ');
    check(lrvx.lastError() === expected, 'lastError() names every part in the way: ' + lrvx.lastError());
    check(held() && splits(split(first), c.files.length), 'and the parts are those of the first');
});

check(splits(lrvx.splitSegment(first, root + '/left_out'), 2), 'every argument left out: an hour a file');
check(splits(lrvx.splitSegment(first, root + '/zero_time', BY_TIME, 0, 0), 2), '0 ns is an hour too');
check(splits(lrvx.splitSegment(first, root + '/zero_count', BY_EVENT_COUNT, 0, 0), 1),
      '0 events are the default');
check(refused(lrvx.splitSegment(first, root + '/negative', BY_TIME, -5)) &&
      lrvx.lastError() === 'lrvx_segment_split: Split interval is negative: -5 ns',
      'a negative interval: ' + lrvx.lastError());
check(splits(lrvx.splitSegment(first, root + '/negative_count', BY_EVENT_COUNT, -5, 4), 2),
      'which a split by count does not look at');
check(splits(lrvx.splitSegment(first, root + '/one_byte', BY_SIZE, 0, 1), 6),
      'one byte a file: every event has its own');
check(splits(lrvx.splitSegment(first, root + '/zero_size', BY_SIZE, 0, 0), 1), '0 bytes are the default');
check(lrvx.lastError() === '', 'a split that works clears lastError(): ' + lrvx.lastError());
var thrown = null;
try { lrvx.splitSegment(first, root + '/negative_size', BY_SIZE, 0, -1); } catch (e) { thrown = e; }
check(thrown instanceof RangeError && events(root + '/negative_size/segment_000000.lrvx') === -1,
      'a negative perFile throws and writes nothing: ' + thrown);
check(refused(lrvx.splitSegment(first, root + '/mode', 7)) &&
      lrvx.lastError() === 'lrvx_segment_split: Unknown split mode: 7', 'mode 7: ' + lrvx.lastError());
var format = lrvx.exportSegment(first, root + '/format/tape.csv', 9);
check(format.success === false && format.eventsExported === 0 &&
      lrvx.lastError() === 'lrvx_segment_export: Unknown export format: 9',
      'format 9: ' + lrvx.lastError());
check(events(root + '/format/tape.csv') === -1, 'and no file');

// ---- mergeSegments: a file or a directory ----
lrvx.recompressSegment(first, root + '/two/a.lrvx', 0);
lrvx.recompressSegment(third, root + '/two/b.lrvx', 0);
['day.lrvx', 'day.floxlog'].forEach(function(name) {
    var file = root + '/file_' + name + '/' + name;
    check(lrvx.mergeSegments(root + '/two', file) === true && lrvx.lastError() === '',
          'mergeSegments to ' + name);
    check(events(file) === 12, 'which is a segment with the events of both');
    check(lrvx.mergeSegments(root + '/two', file) === true && events(file) === 12 &&
          lrvx.validateDataset(root + '/file_' + name).totalSegments === 1,
          'a second merge writes over it');
});
// A writer makes its directory, whatever the extension.
var taken = new DataWriter(root + '/taken.lrvx');
taken.writeTrade(START, START, 100.0, 1.0, 50, 1, true);
taken.destroy();
[['/plain', 1, 12], ['/plain.bin', 1, 12], ['/taken.lrvx', 2, 13]].forEach(function(c) {
    check(lrvx.mergeSegments(root + '/two', root + c[0]) === true && lrvx.lastError() === '',
          'mergeSegments to the directory ' + c[0]);
    var d = lrvx.validateDataset(root + c[0]);
    check(events(root + c[0]) === -1 && d.totalSegments === c[1] && d.totalEvents === c[2],
          'which has ' + c[1] + ' segment(s) with ' + c[2] + ' events');
});

lrvx.recompressSegment(first, root + '/partial/a.lrvx', 0);
var unreadable = root + '/partial/text.lrvx';
lrvx.exportSegment(first, unreadable, CSV);
var reason = 'lrvx_segment_merge: merged 1 segment(s); errors: Cannot open: ' + unreadable;
var fresh = root + '/partial_out/day.lrvx';
check(lrvx.mergeSegments(root + '/partial', fresh) === false && lrvx.lastError() === reason,
      'a partial merge: ' + lrvx.lastError());
check(events(fresh) === 6, 'writes what could be read');
var older = root + '/older/day.lrvx';
lrvx.recompressSegment(tape, older, 0);
lrvx.extractSymbols(older, older, [1]);
check(lrvx.mergeSegments(root + '/partial', older) === false && lrvx.lastError().indexOf(reason) === 0,
      'but not over an older file: ' + lrvx.lastError());
check(events(older) === 3, 'which has its three events');

// ---- metadata.json goes with the events ----
function record(name, symbols) {
    var h = new BinaryLogRecorderHook(root + '/' + name, 0, 0, 'none', 'binance', 'spot');
    symbols.forEach(function(s) { h.addSymbol(s[0], s[1], '', 'USDT', 2, 5); });
    var recorder = h._asRecorderHandle();
    __lrvx_recorder_on_start(recorder);
    symbols.forEach(function(s) {
        __lrvx_recorder_on_trade(recorder, s[0], 100.0, 1.0, true, START + s[2] * SEC);
    });
    __lrvx_recorder_on_stop(recorder);
    h.destroy();
    return root + '/' + name;
}
function names(dir) {
    var reader = new MergedTapeReader([dir]);
    var trades = reader.readTrades().length;
    var out = reader.symbolTable().map(function(s) { return s.exchange + ':' + s.name; }).sort();
    reader.destroy();
    return trades + ' ' + out.join();
}
var named = record('named', [[7, 'BTCUSDT', 0n], [8, 'ETHUSDT', 1n], [7, 'BTCUSDT', 2n]]);
var namedTape = root + '/named_out/tape.lrvx';
check(lrvx.mergeSegments(named, namedTape) === true &&
      names(root + '/named_out') === '3 binance:BTCUSDT,binance:ETHUSDT',
      'after mergeSegments: ' + names(root + '/named_out'));
check(lrvx.extractSymbols(namedTape, root + '/named_symbol/x.lrvx', [7]) === 2 &&
      names(root + '/named_symbol') === '2 binance:BTCUSDT',
      'after extractSymbols: ' + names(root + '/named_symbol'));
check(lrvx.splitSegment(namedTape, root + '/named_parts', BY_SYMBOL).success === true &&
      names(root + '/named_parts') === '3 binance:BTCUSDT,binance:ETHUSDT',
      'after splitSegment: ' + names(root + '/named_parts'));
check(lrvx.exportSegment(namedTape, root + '/named_binary/x.lrvx', BINARY, 0, 0, [8]).success === true &&
      names(root + '/named_binary') === '1 binance:ETHUSDT',
      'after exportSegment: ' + names(root + '/named_binary'));

var unnamed;
lrvx.mergeSegments(root + '/two', root + '/unnamed/day.lrvx');
try { unnamed = names(root + '/unnamed'); } catch (e) { unnamed = 'none'; }
check(unnamed === 'none', 'an input without a metadata.json gives none: ' + unnamed);

var renamed = record('renamed', [[7, 'ETHUSDT', 5n]]);
var conflict = root + '/named_out/more.lrvx';
check(lrvx.mergeSegments(renamed, conflict) === false, 'one id of two instruments is a failure');
check(lrvx.lastError() === 'lrvx_segment_merge: Cannot write output file: ' + conflict +
      ': Symbol 7 is BTCUSDT (binance spot) in ' + root + '/named_out/metadata.json and ' +
      'ETHUSDT (binance spot) in ' + renamed + '/metadata.json', lrvx.lastError());
check(events(conflict) === -1, 'which writes no segment');
check(names(root + '/named_out') === '3 binance:BTCUSDT,binance:ETHUSDT', 'and nothing changed');

// ---- ._* beside the segments ----
lrvx.recompressSegment(first, root + '/mac/tape.lrvx', 0);
lrvx.exportSegment(first, root + '/mac/._tape.lrvx', CSV);
check(lrvx.validateSegment(root + '/mac/._tape.lrvx') === false, '._tape.lrvx is no segment');
var mac = lrvx.validateDataset(root + '/mac');
check(mac.valid === true && mac.totalSegments === 1 && mac.corruptedSegments === 0 &&
      mac.totalEvents === 6, 'validateDataset leaves it out');
var macReader = new DataReader(root + '/mac');
check(macReader.count === 6, 'so does DataReader');
macReader.destroy();
var macMerged = lrvx.mergeDir(root + '/mac', root + '/mac_merged');
check(macMerged.success === true && macMerged.segmentsMerged === 1 && macMerged.eventsWritten === 6 &&
      macMerged.errors.length === 0, 'and mergeDir: ' + macMerged.errors.join(' | '));
check(lrvx.mergeSegments(root + '/mac', root + '/mac_file/day.lrvx') === true && lrvx.lastError() === '',
      'and mergeSegments');
check(splits(lrvx.splitSegment(first, root + '/mac', BY_SYMBOL), 2) &&
      lrvx.validateDataset(root + '/mac').totalSegments === 3, 'a split goes beside it');

if (failed > 0) {
    console.log('\n' + failed + ' check(s) failed');
    throw new Error('segment ops smoke test failed');
}
console.log('\n' + passed + ' check(s) passed');
