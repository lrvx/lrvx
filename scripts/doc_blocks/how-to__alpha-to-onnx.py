given_tape("tape", rows=1200, step=10_000_000_000, books=False)


def dataset_has_rows():
    assert len(X) == len(y) > 100 and np.isfinite(X).all() and np.isfinite(y).all()


SUBST = {"/data/tapes/bybit": "tape"}
AFTER = {"X, y = ds[\"X\"], ds[\"y\"]": dataset_has_rows}
SKIP = {"from sklearn.linear_model import Ridge": "sklearn and skl2onnx are not installed in CI"}
