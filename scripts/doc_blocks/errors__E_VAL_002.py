import types

given_tape("tape")
returns = np.array([0.01, np.nan, -0.02])
trial_sharpes = [0.1, 0.4, 0.2]


class Frame(dict):
    """The part of a pandas DataFrame that the page uses: CI has no pandas."""

    columns = property(lambda self: np.array(list(self)))

    def __getitem__(self, key):
        return types.SimpleNamespace(values=self.get(key))

    def dropna(self, subset):
        good = np.all([np.isfinite(self.get(name)) for name in subset], axis=0)
        return Frame({name: column[good] for name, column in self.items()})


timestamps, opens, highs, lows, closes, volumes = given_bars()
closes[3] = np.nan
df = Frame(ts=timestamps, open=opens, high=highs, low=lows, close=closes, volume=volumes)
engine = lrvx.Engine()


def the_gap_was_refused_and_then_left_out():
    try:
        engine.load_df(df)
    except lrvx.LrvxError as error:
        assert error.code == "E_VAL_002" and "close in row 3" in str(error)
    else:
        raise AssertionError("load_df took a NaN")
    assert engine.bar_count() == len(timestamps) - 1


AFTER = {"# engine.load_df(df)": the_gap_was_refused_and_then_left_out}
