/**
 * Algoritmo Genético Paralelo com MPI para o Problema de Cobertura de Conjuntos
 * Programação Paralela (12041-2026-T1) – Trabalho 2
 * Professor: Dr. Ronaldo Augusto de Lara Gonçalves
 * 
 * Alexandre Tonet Herman - RA 134248
 * Thiago Henrique Calvi - RA 134955
 * Yara Furuzawa Scramin - RA 130296
 */

#ifndef MPI_GENETIC_ALGORITHM_H
#define MPI_GENETIC_ALGORITHM_H

#include "data_structure.h"
#include <mpi.h>

/*
 * MPI version of the genetic algorithm. Must be called by every rank of MPI_COMM_WORLD
 * (1 <= size <= POPULATION_SIZE). Each rank owns a slice of the population; rank 0 is the manager.
 *
 * best_solution:        allocated here on every rank (release with scp_solution_free);
 *                       only meaningful on rank 0
 * base_seed:            same value on every rank; each rank derives its own stream from it
 * convergence_history:  NULL, or (rank 0 only) an array with room for MAX_GENERATION + 1 values
 */
void mpi_genetic_algorithm(SCPSolution* best_solution, SCPInstance* instance, unsigned int base_seed, double* convergence_history);

/* Rank 0 sends data_buffer to every other rank; built with MPI_Send/MPI_Recv only. Call on every rank. */
void bcast_from_manager(void* data_buffer, int num_elements, MPI_Datatype data_type);
#endif