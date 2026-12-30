import sys
import types


class Frame:
    """The few calls of pandas that the page makes: CI has no pandas."""

    def __init__(self, rows):
        self.iloc = rows

    def __getitem__(self, key):
        return types.SimpleNamespace(values=np.array([row[key] for row in self.iloc]))

    def sort_values(self, key, ascending):
        return Frame(sorted(self.iloc, key=lambda row: row[key], reverse=not ascending))

    def head(self):
        return self.iloc[:5]

    def to_csv(self, path, index):
        pathlib.Path(path).write_text("\n".join(map(str, self.iloc)))


sys.modules["pandas"] = types.SimpleNamespace(DataFrame=Frame)

given_my_strategies()
given_csv("data/btcusdt_1m.csv")
given_csv("data/btcusdt_sample.csv")
held_out = given_closes(seed=2)
excess = np.random.default_rng(3).normal(0.0, 0.01, (4, 300))


def sweep_traded():
    assert len(rows) == 15 and all(row["total_trades"] > 0 for row in rows)


def search_traded():
    results = gs.run()
    assert len(results) == 9 and all(r["stats"]["total_trades"] > 0 for r in results)


AFTER = {
    "from my_strategies import SmaCrossover": sweep_traded,
    "gs = lrvx.GridSearch()": search_traded,
}
