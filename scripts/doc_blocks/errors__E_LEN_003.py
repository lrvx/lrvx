single_series = strat_a = np.diff(np.log(given_closes(250, seed=1)))
strat_b = np.diff(np.log(given_closes(250, seed=2)))
strat_c = np.diff(np.log(given_closes(250, seed=3)))
