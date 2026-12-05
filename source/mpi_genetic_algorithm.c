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

static int rank, size;   // this process and number of processes

/*
 * Population split in blocks: the first POPULATION_SIZE % size ranks hold one extra solution.
 * logical id = part_offset(owner) + local position.
 */
// how many solutions rank r has
static int part_size(int r) {
    return POPULATION_SIZE / size + (r < POPULATION_SIZE % size);
}

// first population id of rank r
static int part_offset(int r) {
    int rem = POPULATION_SIZE % size;   // processes with one extra solution
    return r * (POPULATION_SIZE / size) + (r < rem ? r : rem);
}

// rank that has solution id
static int owner_of(int id) {
    int base = POPULATION_SIZE / size, rem = POPULATION_SIZE % size;   // solutions per process and leftover
    int big = rem * (base + 1);   // ids held by the ranks with one extra solution
    return (id < big) ? id / (base + 1) : rem + (id - big) / base;
}

/*
 * Rank that builds the child of parents (pa, pb): the owner if both are on the same rank,
 * otherwise the lower rank when pa + pb (logical ids) is even, the higher one when it is odd.
 */
static int reproducer_of(int pa, int pb) {
    int oa = owner_of(pa), ob = owner_of(pb);   // owner of each parent
    if (oa == ob) return oa;
    int lo = oa < ob ? oa : ob, hi = oa < ob ? ob : oa;   // lower and higher owner
    return ((pa + pb) % 2 == 0) ? lo : hi;
}

/* Broadcast from the manager built only with MPI_Send/MPI_Recv (the functions allowed in the course) */
void bcast_from_manager(void* buf, int count, MPI_Datatype type) {
    int my_rank, n_ranks;   // this process and total
    MPI_Status st;   // receive status
    MPI_Comm_rank(MPI_COMM_WORLD, &my_rank);
    MPI_Comm_size(MPI_COMM_WORLD, &n_ranks);
    if (my_rank == 0)
        for (int r = 1; r < n_ranks; r++)
            MPI_Send(buf, count, type, r, TAG_BCAST, MPI_COMM_WORLD);
    else
        MPI_Recv(buf, count, type, 0, TAG_BCAST, MPI_COMM_WORLD, &st);
}

/* Only the column list travels (size first, then the columns); the receiver rebuilds cost and coverage */
static void send_solution(const SCPSolution* sol, int dest, int tag) {
    int count = (int)sol->num_columns_used;   // number of columns sent
    MPI_Send(&count, 1, MPI_INT, dest, tag, MPI_COMM_WORLD);
    MPI_Send(sol->columns_used, count, MPI_UNSIGNED, dest, tag, MPI_COMM_WORLD);
}

/* 'buffer' must hold instance->num_columns values */
static void recv_solution(SCPSolution* sol, uint* buffer, int src, int tag, SCPInstance* instance) {
    MPI_Status st;   // receive status
    int count;   // number of columns received
    MPI_Recv(&count, 1, MPI_INT, src, tag, MPI_COMM_WORLD, &st);
    MPI_Recv(buffer, count, MPI_UNSIGNED, src, tag, MPI_COMM_WORLD, &st);
    scp_solution_reset(sol, instance);
    for (int i = 0; i < count; i++)
        scp_solution_add_column(sol, (int)buffer[i], instance);
}

// local search (off when compiled with NO_LOCAL_SEARCH)
static void improve(SCPSolution* sol, SCPInstance* instance) {
#ifndef NO_LOCAL_SEARCH
    swap_local_search(sol, instance);
#else
    (void)sol; (void)instance;
#endif
}

// keeps the cheaper solution in best
static void update_best(SCPSolution* best, const SCPSolution* candidate, const SCPInstance* instance) {
    if (candidate->cost < best->cost)
        scp_solution_copy(best, candidate, instance);
}

// sorts by cost, then by id
static int compare_cost_id(const void* a, const void* b) {
    const CostId* x = a;   // first pair
    const CostId* y = b;   // second pair
    if (x->cost != y->cost) return (x->cost > y->cost) - (x->cost < y->cost);
    return x->id - y->id;
}

/*
 * Select Parents: for each tournament the manager broadcasts [continue, ids...], each rank that
 * owns participants sends its cheapest (cost, id) to the manager, who keeps the cheapest overall
 * (lowest id on ties) and accepts it unless it was already chosen. continue = 0 ends the loop on
 * all ranks. Only rank 0 ends up with the parents.
 */
static void select_parents_mpi(int* parents, int num_parents, const SCPSolution* pop, int offset, unsigned int* seed) {
    int msg[1 + TOURNAMENT_SIZE];   // [0] continue flag, then tournament ids
    int count = 0;   // parents chosen so far

    for (;;) {
        if (rank == 0) {
            msg[0] = count < num_parents;
            if (msg[0]) {
                int* ids = random_unique_range_set(seed, 0, POPULATION_SIZE - 1, TOURNAMENT_SIZE);   // drawn participants
                memcpy(&msg[1], ids, TOURNAMENT_SIZE * sizeof(int));
                free(ids);
            }
        }
        bcast_from_manager(msg, 1 + TOURNAMENT_SIZE, MPI_INT);
        if (!msg[0]) break;

        // mine = {cost, id} of the cheapest participant this rank owns (id = POPULATION_SIZE: owns none)
        double mine[2] = { INFINITY, POPULATION_SIZE };
        for (int t = 1; t <= TOURNAMENT_SIZE; t++) {
            int id = msg[t];   // participant id
            if (owner_of(id) != rank) continue;   // only participants owned by this rank compete
            double c = pop[id - offset].cost;   // participant cost
            if (c < mine[0] || (c == mine[0] && id < mine[1])) {
                mine[0] = c;
                mine[1] = id;
            }
        }

        if (rank != 0) {
            if (mine[1] < POPULATION_SIZE)
                MPI_Send(mine, 2, MPI_DOUBLE, 0, TAG_TOURNEY, MPI_COMM_WORLD);
        } else {
            // One message from each other rank that owns participants
            for (int t = 1; t <= TOURNAMENT_SIZE; t++) {
                int owner = owner_of(msg[t]), seen = (owner == 0);   // seen: nothing to receive
                for (int u = 1; u < t; u++)
                    if (owner_of(msg[u]) == owner) seen = 1;
                if (seen) continue;
                double other[2];   // {cost, id} from another rank
                MPI_Status st;   // receive status
                MPI_Recv(other, 2, MPI_DOUBLE, owner, TAG_TOURNEY, MPI_COMM_WORLD, &st);
                if (other[0] < mine[0] || (other[0] == mine[0] && other[1] < mine[1])) {
                    mine[0] = other[0];
                    mine[1] = other[1];
                }
            }
        }

        if (rank == 0) {
            CostId winner = { mine[0], (int)mine[1] };   // tournament winner
            int already_selected = 0;   // avoids repeated parent
            for (int i = 0; i < count; i++)
                if (parents[i] == winner.id) already_selected = 1;
            if (!already_selected)
                parents[count++] = winner.id;
        }
    }
}

/*
 * Elitism: each rank sorts its own (cost, id) pairs and keeps the k best, then the lists are
 * merged pairwise in a tree (half of the active ranks send, the other half merges) until rank 0
 * holds the global k best. Works for any number of ranks. Returns the list length on rank 0.
 */
static int elite_tree(CostId* list, int k, const SCPSolution* pop, int n_local, int offset) {
    int len = n_local;   // entries in list
    for (int i = 0; i < n_local; i++) {
        list[i].cost = pop[i].cost;
        list[i].id = offset + i;
    }
    qsort(list, len, sizeof(CostId), compare_cost_id);
    if (len > k) len = k;

    // A list travels as its length, then [cost0, id0, cost1, id1, ...] as doubles
    double* packed = malloc((2 * k + 1) * sizeof(double));   // list converted to doubles for sending
    for (int step = 1; step < size; step *= 2) {
        if (rank % (2 * step) == step) {
            for (int i = 0; i < len; i++) {
                packed[2 * i] = list[i].cost;
                packed[2 * i + 1] = list[i].id;
            }
            MPI_Send(&len, 1, MPI_INT, rank - step, TAG_ELITE, MPI_COMM_WORLD);
            MPI_Send(packed, 2 * len, MPI_DOUBLE, rank - step, TAG_ELITE, MPI_COMM_WORLD);
            break;   // this rank is no longer active
        }
        if (rank % (2 * step) == 0 && rank + step < size) {
            MPI_Status st;   // receive status
            int received;   // entries coming from the other rank
            MPI_Recv(&received, 1, MPI_INT, rank + step, TAG_ELITE, MPI_COMM_WORLD, &st);
            MPI_Recv(packed, 2 * received, MPI_DOUBLE, rank + step, TAG_ELITE, MPI_COMM_WORLD, &st);
            for (int i = 0; i < received; i++) {
                list[len + i].cost = packed[2 * i];
                list[len + i].id = (int)packed[2 * i + 1];
            }
            len += received;
            qsort(list, len, sizeof(CostId), compare_cost_id);
            if (len > k) len = k;
        }
    }
    free(packed);
    return len;
}

// main loop: each rank keeps part of the population, rank 0 coordinates
void mpi_genetic_algorithm(SCPSolution* best, SCPInstance* instance, unsigned int base_seed, double* convergence_history) {
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);

    unsigned int seed;   // random state of this rank
    random_generator_init(&seed, base_seed, (unsigned int)rank);

    const int n_local = part_size(rank), offset = part_offset(rank);   // size and first id of this rank's part
    const int elite_size = (int)(POPULATION_SIZE * ELITISM_RATE);   // individuals kept each generation
    int mutation_count = (int)(POPULATION_SIZE * MUTATION_RATE);   // children mutated each generation
    if (mutation_count < 1) mutation_count = 1;
    if (mutation_count > PARENT_PAIRS_COUNT) mutation_count = PARENT_PAIRS_COUNT;

    SCPSolution* pop = malloc(n_local * sizeof(SCPSolution));   // this rank's solutions
    SCPSolution* children = malloc(PARENT_PAIRS_COUNT * sizeof(SCPSolution));   // new solutions
    SCPSolution* received = malloc(PARENT_PAIRS_COUNT * sizeof(SCPSolution));   // remote parent of each pair
    uint* col_buffer = malloc(instance->num_columns * sizeof(uint));   // columns being received
    CostId* elite = malloc((n_local + 2 * elite_size) * sizeof(CostId));   // best (cost, id) pairs
    bool_uchar* is_elite = malloc(POPULATION_SIZE * sizeof(bool_uchar));   // marks who is kept
    // plan = [parents (2 per pair) | mutate flag per pair]
    int plan[3 * PARENT_PAIRS_COUNT];   // parents and mutation flags, sent together
    int* parents = plan;   // two parent ids per child
    int* mutate = plan + 2 * PARENT_PAIRS_COUNT;   // 1 if the child is mutated
    int slots[PARENT_PAIRS_COUNT];   // ids replaced by the children
    int history_size = 0;   // values saved in the history

    for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
        scp_solution_empty(&children[i], instance);
        scp_solution_empty(&received[i], instance);
    }
    scp_solution_empty(best, instance);

    // Population generation and local search, each rank on its own slice
    fill_initial_population(pop, n_local, instance, &seed);
    for (int i = 0; i < n_local; i++)
        improve(&pop[i], instance);

    // Initial best: every rank sends its best (cost, id) to the manager, who picks the cheapest,
    // tells everyone its id, and its owner sends the complete solution
    int local_best = best_of_population(pop, n_local);   // best of this rank
    double mine[2] = { pop[local_best].cost, offset + local_best };   // {cost, id} of that best
    if (rank != 0) {
        MPI_Send(mine, 2, MPI_DOUBLE, 0, TAG_BEST, MPI_COMM_WORLD);
    } else {
        for (int r = 1; r < size; r++) {
            double other[2];   // {cost, id} from rank r
            MPI_Status st;   // receive status
            MPI_Recv(other, 2, MPI_DOUBLE, r, TAG_BEST, MPI_COMM_WORLD, &st);
            if (other[0] < mine[0]) {
                mine[0] = other[0];
                mine[1] = other[1];
            }
        }
    }
    int best_id = (int)mine[1];   // best of all ranks
    bcast_from_manager(&best_id, 1, MPI_INT);
    int best_owner = owner_of(best_id);   // rank that has it
    if (rank == 0 && best_owner == 0)
        scp_solution_copy(best, &pop[best_id], instance);
    else if (rank == 0)
        recv_solution(best, col_buffer, best_owner, TAG_BEST, instance);
    else if (rank == best_owner)
        send_solution(&pop[best_id - offset], 0, TAG_BEST);

    if (rank == 0 && convergence_history)
        convergence_history[history_size++] = best->cost;

    for (int generation = 1; generation <= MAX_GENERATION; generation++) {
        select_parents_mpi(parents, 2 * PARENT_PAIRS_COUNT, pop, offset, &seed);

        // The manager also picks which children are mutated, then everyone learns the plan
        if (rank == 0) {
            int* chosen = random_unique_range_set(&seed, 0, PARENT_PAIRS_COUNT - 1, mutation_count);   // children to mutate
            memset(mutate, 0, PARENT_PAIRS_COUNT * sizeof(int));
            for (int i = 0; i < mutation_count; i++)
                mutate[chosen[i]] = 1;
            free(chosen);
        }
        bcast_from_manager(plan, 3 * PARENT_PAIRS_COUNT, MPI_INT);

        // Make Children, step 1: parent exchange with blocking messages. Every rank walks the pairs
        // in the same order and each step involves one sender and one receiver, so it cannot deadlock.
        // (The reproducer owns at least one parent, so at most one parent per pair is remote.)
        for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
            int r = reproducer_of(parents[2 * i], parents[2 * i + 1]);   // rank that builds this child
            for (int j = 0; j < 2; j++) {
                int id = parents[2 * i + j], owner = owner_of(id);   // parent id and its rank
                if (owner == r) continue;
                if (rank == owner)
                    send_solution(&pop[id - offset], r, TAG_PARENT + i);
                else if (rank == r)
                    recv_solution(&received[i], col_buffer, owner, TAG_PARENT + i, instance);
            }
        }
        // Step 2: only after all exchanges, so no rank waits on another's crossover
        for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
            int pa = parents[2 * i], pb = parents[2 * i + 1];   // parent ids
            if (reproducer_of(pa, pb) != rank) continue;

            const SCPSolution* a = (owner_of(pa) == rank) ? &pop[pa - offset] : &received[i];   // first parent
            const SCPSolution* b = (owner_of(pb) == rank) ? &pop[pb - offset] : &received[i];   // second parent

            // Mutate Children and local search on the new generation, by the same rank
            crossover(&children[i], a, b, instance);
            if (mutate[i])
                mutation(&children[i], instance, &seed);
            improve(&children[i], instance);

            if (rank != 0)
                send_solution(&children[i], 0, TAG_CHILD + i);
        }

        // The manager gathers the complete children
        if (rank == 0) {
            for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
                int r = reproducer_of(parents[2 * i], parents[2 * i + 1]);   // rank that built this child
                if (r != 0)
                    recv_solution(&children[i], col_buffer, r, TAG_CHILD + i, instance);
                update_best(best, &children[i], instance);
            }
        }

        // Elitism: global k best by a merge tree, then the first non-elite slots (in id order) get the children
        int elite_len = elite_tree(elite, elite_size, pop, n_local, offset);   // elite size found
        if (rank == 0) {
            memset(is_elite, 0, POPULATION_SIZE * sizeof(bool_uchar));
            for (int e = 0; e < elite_len; e++)
                is_elite[elite[e].id] = 1;
            int next = 0;   // next child to place
            for (int id = 0; id < POPULATION_SIZE && next < PARENT_PAIRS_COUNT; id++)
                if (!is_elite[id]) slots[next++] = id;
            for (; next < PARENT_PAIRS_COUNT; next++)
                slots[next] = -1;
        }
        bcast_from_manager(slots, PARENT_PAIRS_COUNT, MPI_INT);

        for (int j = 0; j < PARENT_PAIRS_COUNT; j++) {
            if (slots[j] < 0) continue;
            int owner = owner_of(slots[j]);   // rank that receives child j
            if (rank == 0 && owner == 0)
                scp_solution_copy(&pop[slots[j]], &children[j], instance);
            else if (rank == 0)
                send_solution(&children[j], owner, TAG_REPLACE + j);
            else if (rank == owner)
                recv_solution(&pop[slots[j] - offset], col_buffer, 0, TAG_REPLACE + j, instance);
        }

        if (rank == 0 && convergence_history)
            convergence_history[history_size++] = best->cost;
    }

    for (int i = 0; i < n_local; i++)
        scp_solution_free(&pop[i]);
    for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
        scp_solution_free(&children[i]);
        scp_solution_free(&received[i]);
    }
    free(pop);
    free(children);
    free(received);
    free(col_buffer);
    free(elite);
    free(is_elite);
}
