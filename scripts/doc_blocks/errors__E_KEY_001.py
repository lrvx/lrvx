import types

eng = lrvx.Engine()
ts_array, opens, highs, lows, closes, volumes = given_bars()


class DataFrame(dict):
    """The two things of a pandas DataFrame that the page needs."""
    def rename(self, columns):
        return DataFrame({columns.get(name, name): v for name, v in self.items()})

    def __getitem__(self, name):
        return types.SimpleNamespace(to_numpy=lambda: self.get(name))


df = DataFrame(timestamp=ts_array, open=opens, high=highs, low=lows, close=closes, vol=volumes)
