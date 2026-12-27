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

if (failed > 0) {
    console.log('\n' + failed + ' check(s) failed');
    throw new Error('segment ops smoke test failed');
}
console.log('\n' + passed + ' check(s) passed');
