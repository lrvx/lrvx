eng = lrvx.Engine()
eng.load_csv(given_csv("btc.csv", step=1_000_000_000), symbol="BTCUSDT")
