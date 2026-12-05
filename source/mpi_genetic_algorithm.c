/**
 * Algoritmo Genético Paralelo com MPI para o Problema de Cobertura de Conjuntos
 * Programação Paralela (12041-2026-T1) – Trabalho 2
 * Professor: Dr. Ronaldo Augusto de Lara Gonçalves
 * 
 * Alexandre Tonet Herman - RA 134248
 * Thiago Henrique Calvi - RA 134955
 * Yara Furuzawa Scramin - RA 130296
 */

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <mpi.h>
#include "mpi_genetic_algorithm.h"
#include "constants.h"
#include "population.h"
#include "crossover.h"
#include "mutation.h"
#include "local_search.h"
#include "random_generator.h"

/* Tag bases; the pair/child index is added to them (PARENT_PAIRS_COUNT must stay < 1000) */
#define TAG_PARENT  1000
#define TAG_CHILD   2000
#define TAG_REPLACE 3000
#define TAG_ELITE   4000
#define TAG_BEST    5000
#define TAG_BCAST   6000
#define TAG_TOURNEY 7000

/* (cost, logical id) pair; travels as two MPI_DOUBLE values */
typedef struct {
    double cost;   // solution cost
    int id;   // position in the whole population
} CostId;

static int process_rank, num_processes;   // this process and number of processes

/*
 * Population split in blocks: the first POPULATION_SIZE % num_processes ranks hold one extra solution.
 * logical id = part_offset(owner) + local position.
 */
// how many solutions the rank 'process' has
static int part_size(int process) {
    return POPULATION_SIZE / num_processes + (process < POPULATION_SIZE % num_processes);
}

// first population id of the rank 'process'
static int part_offset(int process) {
    int extra_solutions = POPULATION_SIZE % num_processes;   // processes with one extra solution
    return process * (POPULATION_SIZE / num_processes) + (process < extra_solutions ? process : extra_solutions);
}

// rank that has solution id
static int owner_of(int solution_id) {
    int solutions_per_process = POPULATION_SIZE / num_processes, extra_solutions = POPULATION_SIZE % num_processes;   // solutions per process and leftover
    int ids_in_larger_slices = extra_solutions * (solutions_per_process + 1);   // ids held by the ranks with one extra solution
    return (solution_id < ids_in_larger_slices) ? solution_id / (solutions_per_process + 1) : extra_solutions + (solution_id - ids_in_larger_slices) / solutions_per_process;
}

/*
 * Rank that builds the child of parents (first_parent_id, second_parent_id): the owner if both are on the same rank,
 * otherwise the lower rank when first_parent_id + second_parent_id (logical ids) is even, the higher one when it is odd.
 */
static int reproducer_of(int first_parent_id, int second_parent_id) {
    int first_parent_owner = owner_of(first_parent_id), second_parent_owner = owner_of(second_parent_id);   // owner of each parent
    if (first_parent_owner == second_parent_owner) return first_parent_owner;
    int lower_rank = first_parent_owner < second_parent_owner ? first_parent_owner : second_parent_owner, higher_rank = first_parent_owner < second_parent_owner ? second_parent_owner : first_parent_owner;   // lower and higher owner
    return ((first_parent_id + second_parent_id) % 2 == 0) ? lower_rank : higher_rank;
}

/* Broadcast from the manager built only with MPI_Send/MPI_Recv (the functions allowed in the course) */
void bcast_from_manager(void* data_buffer, int num_elements, MPI_Datatype data_type) {
    int current_rank, total_ranks;   // this process and total
    MPI_Status receive_status;   // receive status
    MPI_Comm_rank(MPI_COMM_WORLD, &current_rank);
    MPI_Comm_size(MPI_COMM_WORLD, &total_ranks);
    if (current_rank == 0)
        for (int target_rank = 1; target_rank < total_ranks; target_rank++)
            MPI_Send(data_buffer, num_elements, data_type, target_rank, TAG_BCAST, MPI_COMM_WORLD);
    else
        MPI_Recv(data_buffer, num_elements, data_type, 0, TAG_BCAST, MPI_COMM_WORLD, &receive_status);
}

/* Only the column list travels (size first, then the columns); the receiver rebuilds cost and coverage */
static void send_solution(const SCPSolution* solution, int destination_rank, int message_tag) {
    int num_columns = (int)solution->num_columns_used;   // number of columns sent
    MPI_Send(&num_columns, 1, MPI_INT, destination_rank, message_tag, MPI_COMM_WORLD);
    MPI_Send(solution->columns_used, num_columns, MPI_UNSIGNED, destination_rank, message_tag, MPI_COMM_WORLD);
}

/* 'received_columns' must hold instance->num_columns values */
static void recv_solution(SCPSolution* solution, uint* received_columns, int source_rank, int message_tag, SCPInstance* instance) {
    MPI_Status receive_status;   // receive status
    int num_columns;   // number of columns received
    MPI_Recv(&num_columns, 1, MPI_INT, source_rank, message_tag, MPI_COMM_WORLD, &receive_status);
    MPI_Recv(received_columns, num_columns, MPI_UNSIGNED, source_rank, message_tag, MPI_COMM_WORLD, &receive_status);
    scp_solution_reset(solution, instance);
    for (int column_position = 0; column_position < num_columns; column_position++)
        scp_solution_add_column(solution, (int)received_columns[column_position], instance);
}

// local search (off when compiled with NO_LOCAL_SEARCH)
static void improve(SCPSolution* solution, SCPInstance* instance) {
#ifndef NO_LOCAL_SEARCH
    swap_local_search(solution, instance);
#else
    (void)solution; (void)instance;
#endif
}

// keeps the cheaper solution in best_solution
static void update_best(SCPSolution* best_solution, const SCPSolution* candidate_solution, const SCPInstance* instance) {
    if (candidate_solution->cost < best_solution->cost)
        scp_solution_copy(best_solution, candidate_solution, instance);
}

// sorts by cost, then by id
static int compare_cost_id(const void* first_pointer, const void* second_pointer) {
    const CostId* first_pair = first_pointer;   // first pair
    const CostId* second_pair = second_pointer;   // second pair
    if (first_pair->cost != second_pair->cost) return (first_pair->cost > second_pair->cost) - (first_pair->cost < second_pair->cost);
    return first_pair->id - second_pair->id;
}

/*
 * Select Parents: for each tournament the manager broadcasts [continue, ids...], each rank that
 * owns participants sends its cheapest (cost, id) to the manager, who keeps the cheapest overall
 * (lowest id on ties) and accepts it unless it was already chosen. continue = 0 ends the loop on
 * all ranks. Only rank 0 ends up with the parents.
 */
static void select_parents_mpi(int* parent_ids, int num_parents, const SCPSolution* population, int first_local_id, unsigned int* random_seed) {
    int tournament_message[1 + TOURNAMENT_SIZE];   // [0] continue flag, then tournament ids
    int num_chosen = 0;   // parents chosen so far

    for (;;) {
        if (process_rank == 0) {
            tournament_message[0] = num_chosen < num_parents;
            if (tournament_message[0]) {
                int* drawn_ids = random_unique_range_set(random_seed, 0, POPULATION_SIZE - 1, TOURNAMENT_SIZE);   // drawn participants
                memcpy(&tournament_message[1], drawn_ids, TOURNAMENT_SIZE * sizeof(int));
                free(drawn_ids);
            }
        }
        bcast_from_manager(tournament_message, 1 + TOURNAMENT_SIZE, MPI_INT);
        if (!tournament_message[0]) break;

        // local_winner = {cost, id} of the cheapest participant this rank owns (id = POPULATION_SIZE: owns none)
        double local_winner[2] = { INFINITY, POPULATION_SIZE };
        for (int draw_position = 1; draw_position <= TOURNAMENT_SIZE; draw_position++) {
            int solution_id = tournament_message[draw_position];   // participant id
            if (owner_of(solution_id) != process_rank) continue;   // only participants owned by this rank compete
            double participant_cost = population[solution_id - first_local_id].cost;   // participant cost
            if (participant_cost < local_winner[0] || (participant_cost == local_winner[0] && solution_id < local_winner[1])) {
                local_winner[0] = participant_cost;
                local_winner[1] = solution_id;
            }
        }

        if (process_rank != 0) {
            if (local_winner[1] < POPULATION_SIZE)
                MPI_Send(local_winner, 2, MPI_DOUBLE, 0, TAG_TOURNEY, MPI_COMM_WORLD);
        } else {
            // One message from each other rank that owns participants
            for (int draw_position = 1; draw_position <= TOURNAMENT_SIZE; draw_position++) {
                int owner_rank = owner_of(tournament_message[draw_position]), already_received = (owner_rank == 0);   // already_received: nothing to receive
                for (int earlier_position = 1; earlier_position < draw_position; earlier_position++)
                    if (owner_of(tournament_message[earlier_position]) == owner_rank) already_received = 1;
                if (already_received) continue;
                double received_winner[2];   // {cost, id} from another rank
                MPI_Status receive_status;   // receive status
                MPI_Recv(received_winner, 2, MPI_DOUBLE, owner_rank, TAG_TOURNEY, MPI_COMM_WORLD, &receive_status);
                if (received_winner[0] < local_winner[0] || (received_winner[0] == local_winner[0] && received_winner[1] < local_winner[1])) {
                    local_winner[0] = received_winner[0];
                    local_winner[1] = received_winner[1];
                }
            }
        }

        if (process_rank == 0) {
            CostId tournament_winner = { local_winner[0], (int)local_winner[1] };   // tournament winner
            int already_selected = 0;   // avoids repeated parent
            for (int chosen_index = 0; chosen_index < num_chosen; chosen_index++)
                if (parent_ids[chosen_index] == tournament_winner.id) already_selected = 1;
            if (!already_selected)
                parent_ids[num_chosen++] = tournament_winner.id;
        }
    }
}

/*
 * Elitism: each rank sorts its own (cost, id) pairs and keeps the k best, then the lists are
 * merged pairwise in a tree (half of the active ranks send, the other half merges) until rank 0
 * holds the global k best. Works for any number of ranks. Returns the list length on rank 0.
 */
static int elite_tree(CostId* pair_list, int elite_count, const SCPSolution* population, int local_count, int first_local_id) {
    int list_length = local_count;   // entries in list
    for (int pair_index = 0; pair_index < local_count; pair_index++) {
        pair_list[pair_index].cost = population[pair_index].cost;
        pair_list[pair_index].id = first_local_id + pair_index;
    }
    qsort(pair_list, list_length, sizeof(CostId), compare_cost_id);
    if (list_length > elite_count) list_length = elite_count;

    // A list travels as its length, then [cost0, id0, cost1, id1, ...] as doubles
    double* packed_pairs = malloc((2 * elite_count + 1) * sizeof(double));   // list converted to doubles for sending
    for (int merge_step = 1; merge_step < num_processes; merge_step *= 2) {
        if (process_rank % (2 * merge_step) == merge_step) {
            for (int pair_index = 0; pair_index < list_length; pair_index++) {
                packed_pairs[2 * pair_index] = pair_list[pair_index].cost;
                packed_pairs[2 * pair_index + 1] = pair_list[pair_index].id;
            }
            MPI_Send(&list_length, 1, MPI_INT, process_rank - merge_step, TAG_ELITE, MPI_COMM_WORLD);
            MPI_Send(packed_pairs, 2 * list_length, MPI_DOUBLE, process_rank - merge_step, TAG_ELITE, MPI_COMM_WORLD);
            break;   // this rank is no longer active
        }
        if (process_rank % (2 * merge_step) == 0 && process_rank + merge_step < num_processes) {
            MPI_Status receive_status;   // receive status
            int received_count;   // entries coming from the other rank
            MPI_Recv(&received_count, 1, MPI_INT, process_rank + merge_step, TAG_ELITE, MPI_COMM_WORLD, &receive_status);
            MPI_Recv(packed_pairs, 2 * received_count, MPI_DOUBLE, process_rank + merge_step, TAG_ELITE, MPI_COMM_WORLD, &receive_status);
            for (int pair_index = 0; pair_index < received_count; pair_index++) {
                pair_list[list_length + pair_index].cost = packed_pairs[2 * pair_index];
                pair_list[list_length + pair_index].id = (int)packed_pairs[2 * pair_index + 1];
            }
            list_length += received_count;
            qsort(pair_list, list_length, sizeof(CostId), compare_cost_id);
            if (list_length > elite_count) list_length = elite_count;
        }
    }
    free(packed_pairs);
    return list_length;
}

// main loop: each rank keeps part of the population, rank 0 coordinates
void mpi_genetic_algorithm(SCPSolution* best_solution, SCPInstance* instance, unsigned int base_seed, double* convergence_history) {
    MPI_Comm_rank(MPI_COMM_WORLD, &process_rank);
    MPI_Comm_size(MPI_COMM_WORLD, &num_processes);

    unsigned int random_seed;   // random state of this rank
    random_generator_init(&random_seed, base_seed, (unsigned int)process_rank);

    const int local_count = part_size(process_rank), first_local_id = part_offset(process_rank);   // size and first id of this rank's part
    const int elite_size = (int)(POPULATION_SIZE * ELITISM_RATE);   // individuals kept each generation
    int mutation_count = (int)(POPULATION_SIZE * MUTATION_RATE);   // children mutated each generation
    if (mutation_count < 1) mutation_count = 1;
    if (mutation_count > PARENT_PAIRS_COUNT) mutation_count = PARENT_PAIRS_COUNT;

    SCPSolution* population = malloc(local_count * sizeof(SCPSolution));   // this rank's solutions
    SCPSolution* children = malloc(PARENT_PAIRS_COUNT * sizeof(SCPSolution));   // new solutions
    SCPSolution* remote_parents = malloc(PARENT_PAIRS_COUNT * sizeof(SCPSolution));   // remote parent of each pair
    uint* columns_buffer = malloc(instance->num_columns * sizeof(uint));   // columns being received
    CostId* elite_pairs = malloc((local_count + 2 * elite_size) * sizeof(CostId));   // best (cost, id) pairs
    bool_uchar* is_elite = malloc(POPULATION_SIZE * sizeof(bool_uchar));   // marks who is kept
    // plan = [parents (2 per pair) | mutate flag per pair]
    int generation_plan[3 * PARENT_PAIRS_COUNT];   // parents and mutation flags, sent together
    int* parent_ids = generation_plan;   // two parent ids per child
    int* mutate_flags = generation_plan + 2 * PARENT_PAIRS_COUNT;   // 1 if the child is mutated
    int replaced_slots[PARENT_PAIRS_COUNT];   // ids replaced by the children
    int history_size = 0;   // values saved in the history

    for (int pair_index = 0; pair_index < PARENT_PAIRS_COUNT; pair_index++) {
        scp_solution_empty(&children[pair_index], instance);
        scp_solution_empty(&remote_parents[pair_index], instance);
    }
    scp_solution_empty(best_solution, instance);

    // Population generation and local search, each rank on its own slice
    fill_initial_population(population, local_count, instance, &random_seed);
    for (int local_index = 0; local_index < local_count; local_index++)
        improve(&population[local_index], instance);

    // Initial best: every rank sends its best (cost, id) to the manager, who picks the cheapest,
    // tells everyone its id, and its owner sends the complete solution
    int local_best_index = best_of_population(population, local_count);   // best of this rank
    double local_best_pair[2] = { population[local_best_index].cost, first_local_id + local_best_index };   // {cost, id} of that best
    if (process_rank != 0) {
        MPI_Send(local_best_pair, 2, MPI_DOUBLE, 0, TAG_BEST, MPI_COMM_WORLD);
    } else {
        for (int source_rank = 1; source_rank < num_processes; source_rank++) {
            double received_pair[2];   // {cost, id} from rank r
            MPI_Status receive_status;   // receive status
            MPI_Recv(received_pair, 2, MPI_DOUBLE, source_rank, TAG_BEST, MPI_COMM_WORLD, &receive_status);
            if (received_pair[0] < local_best_pair[0]) {
                local_best_pair[0] = received_pair[0];
                local_best_pair[1] = received_pair[1];
            }
        }
    }
    int best_id = (int)local_best_pair[1];   // best of all ranks
    bcast_from_manager(&best_id, 1, MPI_INT);
    int best_owner = owner_of(best_id);   // rank that has it
    if (process_rank == 0 && best_owner == 0)
        scp_solution_copy(best_solution, &population[best_id], instance);
    else if (process_rank == 0)
        recv_solution(best_solution, columns_buffer, best_owner, TAG_BEST, instance);
    else if (process_rank == best_owner)
        send_solution(&population[best_id - first_local_id], 0, TAG_BEST);

    if (process_rank == 0 && convergence_history)
        convergence_history[history_size++] = best_solution->cost;

    for (int generation = 1; generation <= MAX_GENERATION; generation++) {
        select_parents_mpi(parent_ids, 2 * PARENT_PAIRS_COUNT, population, first_local_id, &random_seed);

        // The manager also picks which children are mutated, then everyone learns the plan
        if (process_rank == 0) {
            int* chosen_children = random_unique_range_set(&random_seed, 0, PARENT_PAIRS_COUNT - 1, mutation_count);   // children to mutate
            memset(mutate_flags, 0, PARENT_PAIRS_COUNT * sizeof(int));
            for (int mutation_position = 0; mutation_position < mutation_count; mutation_position++)
                mutate_flags[chosen_children[mutation_position]] = 1;
            free(chosen_children);
        }
        bcast_from_manager(generation_plan, 3 * PARENT_PAIRS_COUNT, MPI_INT);

        // Make Children, step 1: parent exchange with blocking messages. Every rank walks the pairs
        // in the same order and each step involves one sender and one receiver, so it cannot deadlock.
        // (The reproducer owns at least one parent, so at most one parent per pair is remote.)
        for (int pair_index = 0; pair_index < PARENT_PAIRS_COUNT; pair_index++) {
            int reproducer_rank = reproducer_of(parent_ids[2 * pair_index], parent_ids[2 * pair_index + 1]);   // rank that builds this child
            for (int parent_side = 0; parent_side < 2; parent_side++) {
                int solution_id = parent_ids[2 * pair_index + parent_side], owner_rank = owner_of(solution_id);   // parent id and its rank
                if (owner_rank == reproducer_rank) continue;
                if (process_rank == owner_rank)
                    send_solution(&population[solution_id - first_local_id], reproducer_rank, TAG_PARENT + pair_index);
                else if (process_rank == reproducer_rank)
                    recv_solution(&remote_parents[pair_index], columns_buffer, owner_rank, TAG_PARENT + pair_index, instance);
            }
        }
        // Step 2: only after all exchanges, so no rank waits on another's crossover
        for (int pair_index = 0; pair_index < PARENT_PAIRS_COUNT; pair_index++) {
            int first_parent_id = parent_ids[2 * pair_index], second_parent_id = parent_ids[2 * pair_index + 1];   // parent ids
            if (reproducer_of(first_parent_id, second_parent_id) != process_rank) continue;

            const SCPSolution* first_parent = (owner_of(first_parent_id) == process_rank) ? &population[first_parent_id - first_local_id] : &remote_parents[pair_index];   // first parent
            const SCPSolution* second_parent = (owner_of(second_parent_id) == process_rank) ? &population[second_parent_id - first_local_id] : &remote_parents[pair_index];   // second parent

            // Mutate Children and local search on the new generation, by the same rank
            crossover(&children[pair_index], first_parent, second_parent, instance);
            if (mutate_flags[pair_index])
                mutation(&children[pair_index], instance, &random_seed);
            improve(&children[pair_index], instance);

            if (process_rank != 0)
                send_solution(&children[pair_index], 0, TAG_CHILD + pair_index);
        }

        // The manager gathers the complete children
        if (process_rank == 0) {
            for (int pair_index = 0; pair_index < PARENT_PAIRS_COUNT; pair_index++) {
                int reproducer_rank = reproducer_of(parent_ids[2 * pair_index], parent_ids[2 * pair_index + 1]);   // rank that built this child
                if (reproducer_rank != 0)
                    recv_solution(&children[pair_index], columns_buffer, reproducer_rank, TAG_CHILD + pair_index, instance);
                update_best(best_solution, &children[pair_index], instance);
            }
        }

        // Elitism: global k best by a merge tree, then the first non-elite slots (in id order) get the children
        int elite_len = elite_tree(elite_pairs, elite_size, population, local_count, first_local_id);   // elite size found
        if (process_rank == 0) {
            memset(is_elite, 0, POPULATION_SIZE * sizeof(bool_uchar));
            for (int elite_position = 0; elite_position < elite_len; elite_position++)
                is_elite[elite_pairs[elite_position].id] = 1;
            int next_child = 0;   // next child to place
            for (int solution_id = 0; solution_id < POPULATION_SIZE && next_child < PARENT_PAIRS_COUNT; solution_id++)
                if (!is_elite[solution_id]) replaced_slots[next_child++] = solution_id;
            for (; next_child < PARENT_PAIRS_COUNT; next_child++)
                replaced_slots[next_child] = -1;
        }
        bcast_from_manager(replaced_slots, PARENT_PAIRS_COUNT, MPI_INT);

        for (int child_number = 0; child_number < PARENT_PAIRS_COUNT; child_number++) {
            if (replaced_slots[child_number] < 0) continue;
            int owner_rank = owner_of(replaced_slots[child_number]);   // rank that receives this child
            if (process_rank == 0 && owner_rank == 0)
                scp_solution_copy(&population[replaced_slots[child_number]], &children[child_number], instance);
            else if (process_rank == 0)
                send_solution(&children[child_number], owner_rank, TAG_REPLACE + child_number);
            else if (process_rank == owner_rank)
                recv_solution(&population[replaced_slots[child_number] - first_local_id], columns_buffer, 0, TAG_REPLACE + child_number, instance);
        }

        if (process_rank == 0 && convergence_history)
            convergence_history[history_size++] = best_solution->cost;
    }

    for (int local_index = 0; local_index < local_count; local_index++)
        scp_solution_free(&population[local_index]);
    for (int pair_index = 0; pair_index < PARENT_PAIRS_COUNT; pair_index++) {
        scp_solution_free(&children[pair_index]);
        scp_solution_free(&remote_parents[pair_index]);
    }
    free(population);
    free(children);
    free(remote_parents);
    free(columns_buffer);
    free(elite_pairs);
    free(is_elite);
}