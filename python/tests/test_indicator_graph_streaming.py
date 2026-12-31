"""python/tests/test_indicator_graph_streaming.py

``IndicatorGraph.indicator()`` keeps the state of a library indicator between
``step()`` calls instead of computing the whole history again. The values must
not tell the difference, and everything that is not a plain library indicator
on a plain graph must still go through its own ``compute()`` and its own series.

Run from repo root:
    PYTHONPATH=build/python python3 -m pytest python/tests/test_indicator_graph_streaming.py
"""
from __future__ import annotations

import gc
import math
import sys
import threading
import unittest
import weakref
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import numpy as np  # noqa: E402

import lrvx  # noqa: E402

INDICATORS = [
    ("SMA", (7,)),
    ("EMA", (7,)),
    ("RMA", (7,)),
    ("RSI", (6,)),
    ("DEMA", (4,)),
    ("TEMA", (4,)),
    ("WMA", (4,)),
    ("HMA", (4,)),
    ("KAMA", (5, 3, 20)),
    ("Slope", (3,)),
    ("Skewness", (6,)),
    ("Kurtosis", (6,)),
    ("RollingZScore", (6,)),
    ("ShannonEntropy", (12, 6)),
    ("AutoCorrelation", (8, 2)),
    ("Highest", (5,)),
    ("Lowest", (5,)),
]
FIELDS = ("close", "high", "low", "volume")


def random_bars(n: int, seed: int = 7) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(seed)
    close = np.round(100.0 + np.cumsum(rng.normal(0.0, 1.0, n)), 4)
    return {
        "close": close,
        "high": np.round(close + rng.uniform(0.1, 2.0, n), 4),
        "low": np.round(close - rng.uniform(0.1, 2.0, n), 4),
        "volume": np.round(rng.uniform(1.0, 50.0, n), 4),
    }


class GraphTestCase(unittest.TestCase):
    def assertSame(self, actual, expected) -> None:
        """Bit for bit; any NaN equals any NaN."""
        self.assertIsInstance(actual, np.ndarray)
        self.assertEqual(actual.dtype, np.dtype(np.float64))
        expected = np.asarray(expected, dtype=np.float64)
        self.assertEqual(actual.shape, expected.shape)
        differs = (actual.view(np.uint64) != expected.view(np.uint64)) & ~(
            np.isnan(actual) & np.isnan(expected)
        )
        self.assertEqual(np.flatnonzero(differs).tolist(), [])

    def set_bars(self, graph, bars, count: int, symbol: int = 0) -> None:
        graph.set_bars(symbol, *(bars[f][:count] for f in FIELDS))

    def step(self, graph, bars, i: int, symbol: int = 0) -> None:
        graph.step(symbol, *(float(bars[f][i]) for f in FIELDS))


class LibraryIndicatorTests(GraphTestCase):
    def test_values_are_those_of_the_whole_history(self) -> None:
        bars = random_bars(60)
        for name, args in INDICATORS:
            for source in FIELDS:
                with self.subTest(indicator=name, source=source):
                    graph = lrvx.IndicatorGraph()
                    graph.indicator("node", getattr(lrvx, name)(*args), source=source)
                    self.set_bars(graph, bars, 20)
                    for i in range(20, 60):
                        self.step(graph, bars, i)
                        if i % 5 in (1, 2):
                            continue
                        expected = getattr(lrvx, name)(*args).compute(bars[source][: i + 1])
                        self.assertSame(graph.require(0, "node"), expected)
                        self.assertSame(np.array([graph.current(0, "node")]), expected[-1:])

    def test_history_is_not_computed_again(self) -> None:
        bars = random_bars(220)
        for name, args in INDICATORS:
            cls = getattr(lrvx, name)
            compute = cls.compute
            for source in FIELDS:
                lengths: list[int] = []

                def counted(self, values):
                    lengths.append(len(values))
                    return compute(self, values)

                with self.subTest(indicator=name, source=source), mock.patch.object(
                    cls, "compute", counted
                ):
                    graph = lrvx.IndicatorGraph()
                    graph.indicator("node", cls(*args), source=source)
                    self.set_bars(graph, bars, 200)
                    graph.require(0, "node")
                    for i in range(200, 220):
                        self.step(graph, bars, i)
                        graph.current(0, "node")
                    self.assertLessEqual(sum(lengths), 220)

    def test_source_is_close_and_missing_fields_have_their_defaults(self) -> None:
        graph = lrvx.IndicatorGraph()
        graph.indicator("default", lrvx.Highest(1))
        for field in FIELDS:
            graph.indicator(field, lrvx.Highest(1), field)
        graph.set_bars(0, np.array([1.0, 2.0]))
        graph.step(0, 3.0)
        graph.step(0, 4.0, volume=9.0)
        graph.step(0, 5.0, 7.0, 2.0)
        self.assertSame(graph.require(0, "default"), [1.0, 2.0, 3.0, 4.0, 5.0])
        self.assertSame(graph.require(0, "close"), [1.0, 2.0, 3.0, 4.0, 5.0])
        self.assertSame(graph.require(0, "high"), [1.0, 2.0, 3.0, 4.0, 7.0])
        self.assertSame(graph.require(0, "low"), [1.0, 2.0, 3.0, 4.0, 2.0])
        self.assertSame(graph.require(0, "volume"), [0.0, 0.0, 0.0, 9.0, 0.0])

    def test_passed_indicator_is_neither_read_nor_changed(self) -> None:
        bars = random_bars(20)
        passed, twin = lrvx.EMA(3), lrvx.EMA(3)
        for ind in (passed, twin):
            for _ in range(10):
                ind.update(1e6)
        graph = lrvx.IndicatorGraph()
        graph.indicator("node", passed)
        for i in range(20):
            self.step(graph, bars, i)
            self.assertSame(
                graph.require(0, "node"), lrvx.EMA(3).compute(bars["close"][: i + 1])
            )
            self.assertEqual(passed.update(float(i)), twin.update(float(i)))

    def test_nodes_start_again_with_new_history(self) -> None:
        bars, other = random_bars(12, seed=1), random_bars(12, seed=2)
        restarts = {
            "set_bars": lambda g: self.set_bars(g, other, 12),
            "invalidate": lambda g: g.invalidate(0),
            "invalidate_all": lambda g: g.invalidate_all(),
            "reset": lambda g: g.reset(0),
            "reset_all": lambda g: g.reset_all(),
        }
        for name, restart in restarts.items():
            with self.subTest(restart=name):
                graph = lrvx.IndicatorGraph()
                graph.indicator("node", lrvx.EMA(3), source="high")
                self.set_bars(graph, bars, 12)
                graph.require(0, "node")

                restart(graph)
                self.assertIsNone(graph.get(0, "node"))
                if name.startswith("reset"):
                    for i in range(12):
                        self.step(graph, other, i)
                    self.assertIsNone(graph.get(0, "node"))
                high = (bars if name.startswith("invalidate") else other)["high"]
                self.assertSame(graph.require(0, "node"), lrvx.EMA(3).compute(high))
                self.assertSame(graph.high(0), high)

    def test_symbols_are_independent(self) -> None:
        bars = {3: random_bars(30, seed=3), 4: random_bars(30, seed=4)}
        graph = lrvx.IndicatorGraph()
        graph.indicator("node", lrvx.RSI(3))
        for i in range(30):
            for symbol in (3, 4):
                self.step(graph, bars[symbol], i, symbol)
            for symbol in (3, 4):
                self.assertSame(
                    graph.require(symbol, "node"),
                    lrvx.RSI(3).compute(bars[symbol]["close"][: i + 1]),
                )
        graph.reset(3)
        self.assertIsNone(graph.get(3, "node"))
        self.assertIsNotNone(graph.get(4, "node"))

    def test_returned_arrays_belong_to_the_caller(self) -> None:
        bars = random_bars(12)
        graph = lrvx.IndicatorGraph()
        graph.indicator("node", lrvx.EMA(3))
        self.set_bars(graph, bars, 10)
        kept = graph.require(0, "node")
        for overwritten in (graph.require(0, "node"), graph.get(0, "node"), graph.close(0)):
            overwritten[:] = -1.0
        self.step(graph, bars, 10)
        self.assertIsNone(graph.get(0, "node"))
        self.assertSame(graph.require(0, "node"), lrvx.EMA(3).compute(bars["close"][:11]))
        self.assertSame(graph.get(0, "node"), lrvx.EMA(3).compute(bars["close"][:11]))
        self.assertSame(kept, lrvx.EMA(3).compute(bars["close"][:10]))

    def test_node_redefined_between_reads(self) -> None:
        bars = random_bars(14)
        definitions = {
            "SMA(3)": (
                lambda g: g.indicator("node", lrvx.SMA(3)),
                lambda n: lrvx.SMA(3).compute(bars["close"][:n]),
            ),
            "EMA(4) of low": (
                lambda g: g.indicator("node", lrvx.EMA(4), source="low"),
                lambda n: lrvx.EMA(4).compute(bars["low"][:n]),
            ),
            "function": (
                lambda g: g.add_node("node", [], lambda graph, sym: graph.volume(sym) * 2.0),
                lambda n: bars["volume"][:n] * 2.0,
            ),
        }
        for first, (define_first, _) in definitions.items():
            for second, (define_second, second_values) in definitions.items():
                with self.subTest(first=first, second=second):
                    graph = lrvx.IndicatorGraph()
                    define_first(graph)
                    self.set_bars(graph, bars, 10)
                    graph.require(0, "node")

                    define_second(graph)
                    self.assertIsNone(graph.get(0, "node"))
                    self.assertSame(graph.require(0, "node"), second_values(10))
                    for n in range(11, 15):
                        self.step(graph, bars, n - 1)
                        self.assertSame(graph.require(0, "node"), second_values(n))

    def test_function_nodes_use_indicator_nodes(self) -> None:
        bars = random_bars(15)
        graph = lrvx.IndicatorGraph()
        graph.indicator("sma", lrvx.SMA(3))
        graph.indicator("highest", lrvx.Highest(4), source="high")
        graph.add_node("gap", ["sma", "highest"],
                       lambda g, sym: g.get(sym, "highest") - g.get(sym, "sma"))
        graph.add_node("double", [], lambda g, sym: g.require(sym, "sma") * 2.0)
        for i in range(15):
            self.step(graph, bars, i)
            sma = lrvx.SMA(3).compute(bars["close"][: i + 1])
            highest = lrvx.Highest(4).compute(bars["high"][: i + 1])
            self.assertSame(graph.require(0, "double"), sma * 2.0)
            self.assertSame(graph.require(0, "gap"), highest - sma)

    def test_no_bars(self) -> None:
        graph = lrvx.IndicatorGraph()
        graph.indicator("node", lrvx.EMA(1))
        self.assertSame(graph.require(0, "node"), [])
        self.assertTrue(math.isnan(graph.current(0, "node")))
        graph.step(0, 5.0)
        self.assertSame(graph.require(0, "node"), [5.0])


class OwnCodeTests(GraphTestCase):
    """Python code the caller supplied is called, over the whole series."""

    def check_calls(self, indicator, seen: list[np.ndarray]) -> None:
        bars = random_bars(8)
        graph = lrvx.IndicatorGraph()
        graph.indicator("node", indicator, source="low")
        self.set_bars(graph, bars, 5)
        for n in range(5, 9):
            if n > 5:
                self.step(graph, bars, n - 1)
            self.assertSame(graph.require(0, "node"), bars["low"][:n] + 0.5)
            graph.require(0, "node")
            graph.current(0, "node")
        self.assertEqual([len(v) for v in seen], [5, 6, 7, 8])
        self.assertSame(seen[-1], bars["low"])

    def test_compute_of_an_indicator_subclass(self) -> None:
        seen: list[np.ndarray] = []

        class Shifted(lrvx.Highest):
            def compute(self, values):
                seen.append(np.array(values))
                return super().compute(values) + 0.5

        self.check_calls(Shifted(1), seen)

    def test_compute_of_any_object(self) -> None:
        seen: list[np.ndarray] = []

        class Shifted:
            def compute(self, values):
                seen.append(np.array(values))
                return values + 0.5

        self.check_calls(Shifted(), seen)

    def test_series_of_a_graph_subclass(self) -> None:
        class Graph(lrvx.IndicatorGraph):
            def close(self, symbol):
                return super().close(symbol) * 2.0

            def middle(self, symbol):
                return (self.high(symbol) + self.low(symbol)) / 2.0

        bars = random_bars(10)
        graph = Graph()
        graph.indicator("close", lrvx.EMA(3))
        graph.indicator("middle", lrvx.EMA(3), source="middle")
        self.set_bars(graph, bars, 6)
        for n in range(7, 11):
            self.step(graph, bars, n - 1)
            middle = (bars["high"][:n] + bars["low"][:n]) / 2.0
            self.assertSame(graph.require(0, "close"), lrvx.EMA(3).compute(bars["close"][:n] * 2.0))
            self.assertSame(graph.require(0, "middle"), lrvx.EMA(3).compute(middle))

    def test_unusable_source_or_indicator_fails_when_the_node_is_computed(self) -> None:
        graph = lrvx.IndicatorGraph()
        graph.set_bars(0, np.array([1.0, 2.0]))
        graph.indicator("source", lrvx.EMA(3), source="open")
        graph.indicator("inputs", lrvx.ATR(3))
        graph.indicator("compute", object())
        for node, error in (
            ("source", AttributeError),
            ("inputs", TypeError),
            ("compute", AttributeError),
        ):
            with self.subTest(node=node):
                with self.assertRaises(error):
                    graph.require(0, node)
                self.assertIsNone(graph.get(0, node))
                self.assertTrue(math.isnan(graph.current(0, node)))

    def test_indicator_needs_a_graph(self) -> None:
        with self.assertRaises(TypeError):
            lrvx.IndicatorGraph.indicator(object(), "ema", lrvx.EMA(3))


class Shifted:
    def compute(self, values):
        return values + 0.5


class GraphLifetimeTests(GraphTestCase):
    def test_graph_and_indicator_are_released(self) -> None:
        for make in (lambda: lrvx.EMA(3), Shifted):
            for source in ("close", "high"):
                with self.subTest(make=make, source=source):
                    ind = make()
                    before = sys.getrefcount(ind)
                    graph = lrvx.IndicatorGraph()
                    graph.indicator("x", ind, source)
                    graph.step(0, 1.0)
                    graph.require(0, "x")
                    released = weakref.ref(graph)
                    del graph
                    gc.collect()
                    self.assertIsNone(released())
                    self.assertEqual(sys.getrefcount(ind), before)

    def test_graph_keeps_the_callers_indicator(self) -> None:
        graph = lrvx.IndicatorGraph()
        ind = Shifted()
        alive = weakref.ref(ind)
        graph.indicator("x", ind)
        del ind
        gc.collect()
        self.assertIsNotNone(alive())
        graph.step(0, 1.0)
        self.assertEqual(graph.require(0, "x").tolist(), [1.5])

    def test_own_class_named_like_a_library_one(self) -> None:
        own = type("EMA", (Shifted,), {})
        graph = lrvx.IndicatorGraph()
        graph.indicator("x", own())
        graph.step(0, 1.0)
        self.assertEqual(graph.require(0, "x").tolist(), [1.5])

    def test_refused_bars_leave_the_history(self) -> None:
        graph = lrvx.IndicatorGraph()
        graph.indicator("x", lrvx.Highest(1))
        graph.set_bars(0, np.array([1.0, 2.0]))
        graph.require(0, "x")
        with self.assertRaises(Exception):
            graph.set_bars(0, np.array([3.0, 4.0]), np.array([5.0]))
        self.assertEqual(graph.bar_count(0), 2)
        self.assertEqual(graph.get(0, "x").tolist(), [1.0, 2.0])

    def test_nodes_of_one_type_keep_their_own_parameters(self) -> None:
        closes = np.array([5.0, 1.0, 4.0, 2.0, 8.0, 3.0])
        graph = lrvx.IndicatorGraph()
        for period in range(1, 6):
            graph.indicator(f"sma{period}", lrvx.SMA(period))
        graph.set_bars(0, closes)
        for period in range(1, 6):
            np.testing.assert_array_equal(
                graph.require(0, f"sma{period}"), lrvx.SMA(period).compute(closes))

    def test_two_threads_read_one_node(self) -> None:
        graph = lrvx.IndicatorGraph()
        graph.indicator("x", lrvx.Highest(1))
        closes = np.arange(500_000, dtype=float)
        graph.set_bars(0, closes)
        start = threading.Barrier(2)
        results = []

        def read():
            start.wait()
            try:
                results.append(graph.require(0, "x"))
            except Exception as error:
                results.append(error)

        threads = [threading.Thread(target=read) for _ in range(2)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        for got in results:
            np.testing.assert_array_equal(got, closes)

    def test_node_loads_the_bars_itself(self) -> None:
        def load(graph, symbol):
            graph.set_bars(symbol, np.array([1.0, 2.0, 3.0]))
            return graph.close(symbol)

        graph = lrvx.IndicatorGraph()
        graph.add_node("load", [], load)
        graph.add_node("twice", ["load"], lambda g, sym: g.get(sym, "load") * 2.0)
        self.assertSame(graph.require(0, "twice"), [2.0, 4.0, 6.0])


if __name__ == "__main__":
    unittest.main()
