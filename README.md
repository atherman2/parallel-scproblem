# Parallel SCProblem

## Compiling

Command | Action
--- | ---
`make` or `make seq` | to compile the sequential executable
`make run_seq file=<file>` | to run the sequential executable with `<file>`
`make para` | to compile the parallel (threads) executable
`make run file=<file>` | to run the parallel (threads) executable with `<file>`
`make mpi` | to compile the MPI executable
`make run_mpi file=<file> np=<p>` | to run the MPI executable with `<p>` processes (default 4)
`mpirun -np <p> build/mpi_scproblem <file> <seed> --verify` | to run the MPI executable and compare it with the sequential version
`make clean` | to remove the executables

## Files and paths

Nonexistent paths must be created

File/Path | Description
--- | ---
`source/` | `.c` source files
`headers/` | `.h` files
`Testing/` | test/input files
`para_main.c` | parallel executable main file
`seq_main.c` | sequential executable main file
`mpi_main.c` | MPI executable main file
`*/data_structure.x` | code related to problem/solution structs
`*/genetic.x` | code related to the genetic algorithm
`*/random.x` | code related to random generation
`headers/util.h` | utility code, included in multiple files
