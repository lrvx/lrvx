given_csv("data.csv")


def report_shows_the_run():
    assert stats["total_trades"]
    html = pathlib.Path("report.html").read_text()
    assert "My strategy" in html and "SMA(10/30) on BTCUSDT" in html


AFTER = {"from lrvx.report import write_html": report_shows_the_run}
