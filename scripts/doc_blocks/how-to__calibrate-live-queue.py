now_ns, fill_ns = T0, T0 + 3_000_000_000


def helper_wrote_a_sample():
    assert cal.sample_count() == 2
    # The analytical fit takes samples of one shrink count only. The truth of
    # these ones halves every 45 seconds.
    cal.clear()
    for i in range(60):
        cal.record_sample(i, 100.0, 100.0 * 0.5 ** (i / 45), i * 1_000_000_000, 0)


def fit_finds_the_half_life():
    assert round(result.half_life_ns / 1e9, 3) == 45


AFTER = {
    "helper = cal.test_order_helper(symbol=1, size=0.001)": helper_wrote_a_sample,
    'result = cal.fit(method="grid")        # default': fit_finds_the_half_life,
}
