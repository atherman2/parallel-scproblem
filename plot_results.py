import os

import pandas as pd
import matplotlib.pyplot as plt

# Raw results written by results/bench.sh, one line per run:
# instance,version,workers,rep,time,cost,valid   (version: seq | threads | mpi)
results_file = "results/results.csv"
# Figures go next to the LaTeX report (created if it does not exist yet)
output_dir = "docs/figuras"
os.makedirs(output_dir, exist_ok=True)

df = pd.read_csv(results_file, names=["instance", "version", "workers", "rep", "time", "cost", "valid"])
assert df["valid"].all(), "some run produced an invalid solution"
mean = df.groupby(["instance", "version", "workers"])[["time", "cost"]].mean()

instances = list(dict.fromkeys(df["instance"]))
workers = [1, 2, 4, 8]
names = {"Teste_01": "Teste1", "Teste_05": "Teste5", "Wren_01": "Wren01", "Wren_04": "Wren04"}

# One light->dark ramp per parallel version (darker = more workers), gray for sequential
GRAY = "#8c8c8c"
BLUE = ["#84b9f3", "#338ced", "#1b64be", "#0e3d7e"]     # threads
ORANGE = ["#f9a97f", "#f47230", "#c9531a", "#8f3a10"]   # MPI
SERIES = ["#257de0", "#f47230", "#00b894", "#f2a600"]   # one color per instance

configs = [("seq", 1, "Sequencial", GRAY)]
configs += [("threads", w, f"{w} thread(s)", BLUE[i]) for i, w in enumerate(workers)]
configs += [("mpi", w, f"{w} processo(s)", ORANGE[i]) for i, w in enumerate(workers)]

plt.rcParams.update({"axes.spines.top": False, "axes.spines.right": False,
                     "axes.grid": True, "grid.color": "#e6e6e6", "axes.axisbelow": True})


def bars(ax, cfgs, values_by_config, x_labels):
    """Grouped bars: one group per x label, one bar per configuration (white edge separates neighbours)."""
    n = len(cfgs)
    width = 0.8 / n
    for i, (cfg, vals) in enumerate(zip(cfgs, values_by_config)):
        xs = [g + (i - (n - 1) / 2) * width for g in range(len(x_labels))]
        ax.bar(xs, vals, width, color=cfg[3], label=cfg[2], edgecolor="white", linewidth=0.6)
    ax.set_xticks(range(len(x_labels)), x_labels)
    ax.grid(axis="x", visible=False)


# ---------- Figure 1: average execution time, one panel per instance (each with its own scale) ----------
fig, axes = plt.subplots(1, len(instances), figsize=(13, 4))
for ax, inst in zip(axes, instances):
    bars(ax, configs, [[mean.loc[(inst, v, w), "time"]] for v, w, _, _ in configs], [names.get(inst, inst)])
    ax.set_xticks([])
    ax.set_title(names.get(inst, inst))
axes[0].set_ylabel("Tempo médio (s)")
handles, labels = axes[0].get_legend_handles_labels()
fig.legend(handles, labels, loc="lower center", ncol=len(configs), frameon=False, fontsize=8.5)
fig.tight_layout(rect=(0, 0.08, 1, 1))
fig.savefig(os.path.join(output_dir, "fig_time.png"), dpi=200)
plt.close(fig)

# ---------- Figure 2: speedup = sequential time / parallel time, threads and MPI side by side ----------
fig, axes = plt.subplots(1, 2, figsize=(11, 4.5), sharey=True)
for ax, (version, title) in zip(axes, [("threads", "Threads"), ("mpi", "MPI")]):
    for color, inst in zip(SERIES, instances):
        seq_time = mean.loc[(inst, "seq", 1), "time"]
        speedup = [seq_time / mean.loc[(inst, version, w), "time"] for w in workers]
        ax.plot(workers, speedup, marker="o", markersize=6, linewidth=2, color=color, label=names.get(inst, inst))
    ax.plot(workers, workers, "k--", linewidth=1, label="Ideal")
    ax.axhline(1, color="#8c8c8c", linewidth=1, linestyle=":")  # below this line the version is slower than sequential
    ax.set_xticks(workers)
    ax.set_title(title)
    ax.set_xlabel("Número de threads" if version == "threads" else "Número de processos")
axes[0].set_ylabel("Speedup")
axes[1].legend(frameon=False)
fig.tight_layout()
fig.savefig(os.path.join(output_dir, "fig_speedup.png"), dpi=200)
plt.close(fig)

# ---------- Figure 3: average cost relative to the sequential one (sequential = 100%) ----------
# Costs have very different scales between instances, so each value is divided by the
# sequential average of its own instance.
fig, ax = plt.subplots(figsize=(12, 4.5))
parallel = configs[1:]   # the sequential reference is the dashed line, not a bar
bars(ax, parallel, [[100 * mean.loc[(i, v, w), "cost"] / mean.loc[(i, "seq", 1), "cost"] for i in instances]
          for v, w, _, _ in parallel], [names.get(i, i) for i in instances])
ax.axhline(100, color="k", linestyle="--", linewidth=1, label="Sequencial (100%)")
ax.set_ylim(0, 110)
ax.set_ylabel("Custo em relação ao sequencial (%)")
ax.legend(loc="lower center", bbox_to_anchor=(0.5, -0.28), ncol=5, frameon=False, fontsize=8.5)
fig.tight_layout()
fig.savefig(os.path.join(output_dir, "fig_cost.png"), dpi=200)
plt.close(fig)
