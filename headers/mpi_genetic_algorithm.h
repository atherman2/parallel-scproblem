#ifndef MPI_GENETIC_ALGORITHM_H
#define MPI_GENETIC_ALGORITHM_H

#include "data_structure.h"

/*
 * MPI version of the genetic algorithm. Must be called by every rank of MPI_COMM_WORLD
 * (1 <= size <= POPULATION_SIZE). Each rank owns a slice of the population; rank 0 is the manager.
 *
 * best:                 allocated here on every rank (release with scp_solution_free);
 *                       only meaningful on rank 0
 * base_seed:            same value on every rank; each rank derives its own stream from it
 * convergence_history:  NULL, or (rank 0 only) an array with room for MAX_GENERATION + 1 values
 */
void mpi_genetic_algorithm(SCPSolution* best, SCPInstance* instance, unsigned int base_seed, double* convergence_history);

#endif
