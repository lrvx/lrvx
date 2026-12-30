executor = lrvx.SimulatedExecutor()


def prints_the_mode():
    assert executor.fok_mode() == "single_price"


AFTER = {'executor.set_fok_mode("single_price")': prints_the_mode}
