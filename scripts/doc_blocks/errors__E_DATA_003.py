given_tape("tape")
book_agg = lrvx.BookSnapshotBinAggregator(10**9, 5)


def books_counted():
    assert len(book_agg.result())


AFTER = {"reader.run([book_agg], n_threads=1)": books_counted}
