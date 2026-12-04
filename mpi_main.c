#include "constants.h"
#include "data_structure.h"
#include "random_generator.h"
#include "mpi_genetic_algorithm.h"
#include "util.h"
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>

/* Usage: mpirun -np <p> mpi_scproblem [instance_file] [base_seed] */
int main(int argc, char* argv[]) {
	MPI_Init(&argc, &argv);
	int rank, size;
	MPI_Comm_rank(MPI_COMM_WORLD, &rank);
	MPI_Comm_size(MPI_COMM_WORLD, &size);

	// Every rank must own at least one solution of the population (every rank sees size, so all stop)
	if (size > POPULATION_SIZE) {
		if (rank == 0)
			fprintf(stderr, "ERROR: process count must be between 1 and %d\n", POPULATION_SIZE);
		MPI_Finalize();
		return 1;
	}

	// Every rank reads the instance itself (single machine or shared file system)
	char* file_path = (argc > 1) ? argv[1] : "tests/Wren_03.dat";
	SCPInstance instance;
	// The manager collects whether each rank read the file and tells everyone if all did
	int ok = read_scp_instance(&instance, file_path), all_ok = ok;
	if (rank != 0) {
		MPI_Send(&ok, 1, MPI_INT, 0, 0, MPI_COMM_WORLD);
	} else {
		MPI_Status st;
		for (int r = 1; r < size; r++) {
			int other;
			MPI_Recv(&other, 1, MPI_INT, r, 0, MPI_COMM_WORLD, &st);
			all_ok = all_ok && other;
		}
	}
	bcast_from_manager(&all_ok, 1, MPI_INT);
	if (!all_ok) {
		free_scp_instance(&instance);
		MPI_Finalize();
		return 1;
	}

	unsigned int base_seed = 0;
	if (rank == 0)
		base_seed = (argc > 2) ? (unsigned int)strtoul(argv[2], NULL, 10) : random_seed_from_time();
	bcast_from_manager(&base_seed, 1, MPI_UNSIGNED);

	double* history = (rank == 0) ? malloc(sizeof(double) * (MAX_GENERATION + 1)) : NULL;
	SCPSolution best_sol;

	MPI_Barrier(MPI_COMM_WORLD);
	double start = wall_time_seconds();
	mpi_genetic_algorithm(&best_sol, &instance, base_seed, history);
	MPI_Barrier(MPI_COMM_WORLD);
	double elapsed_seconds = wall_time_seconds() - start;

	if (rank == 0) {
		printf("MPI genetic algorithm (%d processes, seed %u) finished in %f seconds\nSolution found cost: %f\nColumns used: ",
		       size, base_seed, elapsed_seconds, best_sol.cost);
		scp_solution_print_columns_used(&best_sol);
		if (verify_scp_solution(&best_sol, &instance))
			printf("MPI solution is valid and was sequentially verified\n");
		else
			printf("MPI solution is not valid by the sequential verification\n");
	}

	free(history);
	scp_solution_free(&best_sol);
	free_scp_instance(&instance);
	MPI_Finalize();
	return 0;
}
