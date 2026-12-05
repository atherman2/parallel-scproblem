/**
 * Algoritmo Genético Paralelo com MPI para o Problema de Cobertura de Conjuntos
 * Programação Paralela (12041-2026-T1) – Trabalho 2
 * Professor: Dr. Ronaldo Augusto de Lara Gonçalves
 * 
 * Alexandre Tonet Herman - RA 134248
 * Thiago Henrique Calvi - RA 134955
 * Yara Furuzawa Scramin - RA 130296
 */

#include "constants.h"
#include "data_structure.h"
#include "random_generator.h"
#include "mpi_genetic_algorithm.h"
#include "util.h"
#include "genetic_algorithm.h"
#include <string.h>
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>



// runs the sequential version with the same seed and compares the answers
static void verify_against_sequential(const SCPSolution* parallel_solution, SCPInstance* instance,
                                      unsigned int base_seed) {
	SCPSolution sequential_solution;          // solution found by the sequential version
	unsigned int sequential_seed = base_seed; // copy, because the algorithm changes the seed

	genetic_algorithm(&sequential_solution, instance, &sequential_seed, NULL);

	// tolerance because decimal costs can differ in the last digits when summed in another order
	int same_cost = (fabs(sequential_solution.cost - parallel_solution->cost) < 1e-6);
	// Same set of columns? (the order inside the solution does not matter)
	int same_columns = (sequential_solution.num_columns_used == parallel_solution->num_columns_used);
	for (uint column_position = 0; same_columns && column_position < sequential_solution.num_columns_used; column_position++)
		same_columns = parallel_solution->column_used[sequential_solution.columns_used[column_position]];

	printf("\n--- Verification: sequential x parallel ---\n");
	printf("Sequential cost: %f | Parallel cost: %f\n", sequential_solution.cost, parallel_solution->cost);
	printf("Columns: %s\n", same_columns ? "EQUAL" : "DIFFERENT");
	printf("Result: %s\n", (same_cost && same_columns) ? "EQUAL" : "DIFFERENT");

	scp_solution_free(&sequential_solution);
}



// reads the instance, runs the parallel algorithm and prints the result
/* Usage: mpirun -np <p> mpi_scproblem [instance_file] [base_seed] [--verify] */
int main(int argc, char* argv[]) {
	MPI_Init(&argc, &argv);
	int process_rank, num_processes;   // this process and number of processes
	MPI_Comm_rank(MPI_COMM_WORLD, &process_rank);
	MPI_Comm_size(MPI_COMM_WORLD, &num_processes);

	// The user asks for the test by writing (--verify as the last argument)
	int run_verification = 0;	// 1 = compare with the sequential version at the end
	if (argc > 1 && strcmp(argv[argc - 1], "--verify") == 0) {
		run_verification = 1;
		argc--;	// the rest of the program does not see the flag
	}

	// Every rank must own at least one solution of the population (every rank sees size, so all stop)
	if (num_processes > POPULATION_SIZE) {
		if (process_rank == 0)
			fprintf(stderr, "ERROR: process count must be between 1 and %d\n", POPULATION_SIZE);
		MPI_Finalize();
		return 1;
	}

	// Every rank reads the instance itself (single machine or shared file system)
	char* file_path = (argc > 1) ? argv[1] : "Testing/Wren_04.dat";   // instance file
	SCPInstance instance;   // problem data
	// The manager collects whether each rank read the file and tells everyone if all did
	int read_ok = read_scp_instance(&instance, file_path), all_read_ok = read_ok;   // file read here / in every process
	if (process_rank != 0) {
		MPI_Send(&read_ok, 1, MPI_INT, 0, 0, MPI_COMM_WORLD);
	} else {
		MPI_Status receive_status;   // receive status
		for (int source_rank = 1; source_rank < num_processes; source_rank++) {
			int other_read_ok;   // ok flag from another process
			MPI_Recv(&other_read_ok, 1, MPI_INT, source_rank, 0, MPI_COMM_WORLD, &receive_status);
			all_read_ok = all_read_ok && other_read_ok;
		}
	}
	bcast_from_manager(&all_read_ok, 1, MPI_INT);
	if (!all_read_ok) {
		free_scp_instance(&instance);
		MPI_Finalize();
		return 1;
	}

	unsigned int base_seed = 0;   // same seed for every process
	if (process_rank == 0)
		base_seed = (argc > 2) ? (unsigned int)strtoul(argv[2], NULL, 10) : random_seed_from_time();
	bcast_from_manager(&base_seed, 1, MPI_UNSIGNED);

	double* cost_history = (process_rank == 0) ? malloc(sizeof(double) * (MAX_GENERATION + 1)) : NULL;   // best cost per generation
	SCPSolution best_solution;   // final solution

	MPI_Barrier(MPI_COMM_WORLD);
	double start_time = wall_time_seconds();   // start time
	mpi_genetic_algorithm(&best_solution, &instance, base_seed, cost_history);
	MPI_Barrier(MPI_COMM_WORLD);
	double elapsed_seconds = wall_time_seconds() - start_time;   // execution time

	if (process_rank == 0) {
		printf("MPI genetic algorithm (%d processes, seed %u) finished in %f seconds\nSolution found cost: %f\nColumns used: ",
		       num_processes, base_seed, elapsed_seconds, best_solution.cost);
		scp_solution_print_columns_used(&best_solution);
		if (verify_scp_solution(&best_solution, &instance))
			printf("MPI solution is valid and was sequentially verified\n");
		else
			printf("MPI solution is not valid by the sequential verification\n");
		
		if (run_verification)
			verify_against_sequential(&best_solution, &instance, base_seed);
	}

	free(cost_history);
	scp_solution_free(&best_solution);
	free_scp_instance(&instance);
	MPI_Finalize();
	return 0;
}