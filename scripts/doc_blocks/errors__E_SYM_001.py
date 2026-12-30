given_csv("btc.csv")


def signal_for_a_symbol_without_data():
    signals.buy(T0, 1.0, symbol="ETHUSDT")


def message_names_the_symbol():
    try:
        eng.run(signals)
    except lrvx.LrvxError as error:
        assert error.code == "E_SYM_001" and "ETHUSDT" in error.message
    else:
        raise AssertionError("the unknown symbol was accepted")


AFTER = {
    "bt = lrvx.BacktestRunner(reg)": signal_for_a_symbol_without_data,
    "except lrvx.LrvxError as e:": message_names_the_symbol,
}
