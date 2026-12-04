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

/* Same memory layout as MPI_DOUBLE_INT, used for (cost, logical id) pairs */
typedef struct {
    double cost;
    int id;
} CostId;

static int rank, size;

/*
 * Population split in blocks: the first POPULATION_SIZE % size ranks hold one extra solution.
 * logical id = part_offset(owner) + local position.
 */
static int part_size(int r) {
    return POPULATION_SIZE / size + (r < POPULATION_SIZE % size);
}

static int part_offset(int r) {
    int rem = POPULATION_SIZE % size;
    return r * (POPULATION_SIZE / size) + (r < rem ? r : rem);
}

static int owner_of(int id) {
    int base = POPULATION_SIZE / size, rem = POPULATION_SIZE % size;
    int big = rem * (base + 1);   // ids held by the ranks with one extra solution
    return (id < big) ? id / (base + 1) : rem + (id - big) / base;
}

/*
 * Rank that builds the child of parents (pa, pb): the owner if both are on the same rank,
 * otherwise the lower rank when pa + pb (logical ids) is even, the higher one when it is odd.
 */
static int reproducer_of(int pa, int pb) {
    int oa = owner_of(pa), ob = owner_of(pb);
    if (oa == ob) return oa;
    int lo = oa < ob ? oa : ob, hi = oa < ob ? ob : oa;
    return ((pa + pb) % 2 == 0) ? lo : hi;
}

/* Only the column list travels; the receiver rebuilds cost and coverage */
static void send_solution(const SCPSolution* sol, int dest, int tag) {
    MPI_Send(sol->columns_used, (int)sol->num_columns_used, MPI_UNSIGNED, dest, tag, MPI_COMM_WORLD);
}

/* 'buffer' must hold instance->num_columns values */
static void recv_solution(SCPSolution* sol, uint* buffer, int src, int tag, SCPInstance* instance) {
    MPI_Status status;
    int count;
    MPI_Recv(buffer, (int)instance->num_columns, MPI_UNSIGNED, src, tag, MPI_COMM_WORLD, &status);
    MPI_Get_count(&status, MPI_UNSIGNED, &count);
    scp_solution_reset(sol, instance);
    for (int i = 0; i < count; i++)
        scp_solution_add_column(sol, (int)buffer[i], instance);
}

static void improve(SCPSolution* sol, SCPInstance* instance) {
#ifndef NO_LOCAL_SEARCH
    swap_local_search(sol, instance);
#else
    (void)sol; (void)instance;
#endif
}

static void update_best(SCPSolution* best, const SCPSolution* candidate, const SCPInstance* instance) {
    if (candidate->cost < best->cost)
        scp_solution_copy(best, candidate, instance);
}

static int compare_cost_id(const void* a, const void* b) {
    const CostId* x = a;
    const CostId* y = b;
    if (x->cost != y->cost) return (x->cost > y->cost) - (x->cost < y->cost);
    return x->id - y->id;
}

/*
 * Select Parents: for each tournament the manager broadcasts [continue, ids...], every rank
 * reports the cheapest participant it owns and a MINLOC reduction gives the winner to the
 * manager, who accepts it unless it was already chosen. continue = 0 ends the loop on all ranks.
 * Only rank 0 ends up with the parents.
 */
static void select_parents_mpi(int* parents, int num_parents, const SCPSolution* pop, int offset, unsigned int* seed) {
    int msg[1 + TOURNAMENT_SIZE];
    int count = 0;

    for (;;) {
        if (rank == 0) {
            msg[0] = count < num_parents;
            if (msg[0]) {
                int* ids = random_unique_range_set(seed, 0, POPULATION_SIZE - 1, TOURNAMENT_SIZE);
                memcpy(&msg[1], ids, TOURNAMENT_SIZE * sizeof(int));
                free(ids);
            }
        }
        MPI_Bcast(msg, 1 + TOURNAMENT_SIZE, MPI_INT, 0, MPI_COMM_WORLD);
        if (!msg[0]) break;

        CostId mine = { INFINITY, POPULATION_SIZE }, winner;
        for (int t = 1; t <= TOURNAMENT_SIZE; t++) {
            int id = msg[t];
            if (owner_of(id) == rank && pop[id - offset].cost < mine.cost) {
                mine.cost = pop[id - offset].cost;
                mine.id = id;
            }
        }
        MPI_Reduce(&mine, &winner, 1, MPI_DOUBLE_INT, MPI_MINLOC, 0, MPI_COMM_WORLD);

        if (rank == 0) {
            int already_selected = 0;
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
    int len = n_local;
    for (int i = 0; i < n_local; i++) {
        list[i].cost = pop[i].cost;
        list[i].id = offset + i;
    }
    qsort(list, len, sizeof(CostId), compare_cost_id);
    if (len > k) len = k;

    for (int step = 1; step < size; step *= 2) {
        if (rank % (2 * step) == step) {
            MPI_Send(list, len, MPI_DOUBLE_INT, rank - step, TAG_ELITE, MPI_COMM_WORLD);
            break;   // this rank is no longer active
        }
        if (rank % (2 * step) == 0 && rank + step < size) {
            MPI_Status status;
            int received;
            MPI_Recv(list + len, k, MPI_DOUBLE_INT, rank + step, TAG_ELITE, MPI_COMM_WORLD, &status);
            MPI_Get_count(&status, MPI_DOUBLE_INT, &received);
            len += received;
            qsort(list, len, sizeof(CostId), compare_cost_id);
            if (len > k) len = k;
        }
    }
    return len;
}

void mpi_genetic_algorithm(SCPSolution* best, SCPInstance* instance, unsigned int base_seed, double* convergence_history) {
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &size);

    unsigned int seed;
    random_generator_init(&seed, base_seed, (unsigned int)rank);

    const int n_local = part_size(rank), offset = part_offset(rank);
    const int elite_size = (int)(POPULATION_SIZE * ELITISM_RATE);
    int mutation_count = (int)(POPULATION_SIZE * MUTATION_RATE);
    if (mutation_count < 1) mutation_count = 1;
    if (mutation_count > PARENT_PAIRS_COUNT) mutation_count = PARENT_PAIRS_COUNT;

    SCPSolution* pop = malloc(n_local * sizeof(SCPSolution));
    SCPSolution* children = malloc(PARENT_PAIRS_COUNT * sizeof(SCPSolution));
    SCPSolution received_parent;
    uint* col_buffer = malloc(instance->num_columns * sizeof(uint));
    CostId* elite = malloc((n_local + 2 * elite_size) * sizeof(CostId));
    bool_uchar* is_elite = malloc(POPULATION_SIZE * sizeof(bool_uchar));
    // plan = [parents (2 per pair) | mutate flag per pair]
    int plan[3 * PARENT_PAIRS_COUNT];
    int* parents = plan;
    int* mutate = plan + 2 * PARENT_PAIRS_COUNT;
    int slots[PARENT_PAIRS_COUNT];
    MPI_Request requests[2 * PARENT_PAIRS_COUNT];
    int history_size = 0;

    for (int i = 0; i < PARENT_PAIRS_COUNT; i++)
        scp_solution_empty(&children[i], instance);
    scp_solution_empty(&received_parent, instance);
    scp_solution_empty(best, instance);

    // Population generation and local search, each rank on its own slice
    fill_initial_population(pop, n_local, instance, &seed);
    for (int i = 0; i < n_local; i++)
        improve(&pop[i], instance);

    // Initial best: MINLOC over (cost, id), then its owner sends it to the manager
    int local_best = best_of_population(pop, n_local);
    CostId mine = { pop[local_best].cost, offset + local_best }, winner;
    MPI_Allreduce(&mine, &winner, 1, MPI_DOUBLE_INT, MPI_MINLOC, MPI_COMM_WORLD);
    int best_owner = owner_of(winner.id);
    if (rank == 0 && best_owner == 0)
        scp_solution_copy(best, &pop[winner.id], instance);
    else if (rank == 0)
        recv_solution(best, col_buffer, best_owner, TAG_BEST, instance);
    else if (rank == best_owner)
        send_solution(&pop[winner.id - offset], 0, TAG_BEST);

    if (rank == 0 && convergence_history)
        convergence_history[history_size++] = best->cost;

    for (int generation = 1; generation <= MAX_GENERATION; generation++) {
        select_parents_mpi(parents, 2 * PARENT_PAIRS_COUNT, pop, offset, &seed);

        // The manager also picks which children are mutated, then everyone learns the plan
        if (rank == 0) {
            int* chosen = random_unique_range_set(&seed, 0, PARENT_PAIRS_COUNT - 1, mutation_count);
            memset(mutate, 0, PARENT_PAIRS_COUNT * sizeof(int));
            for (int i = 0; i < mutation_count; i++)
                mutate[chosen[i]] = 1;
            free(chosen);
        }
        MPI_Bcast(plan, 3 * PARENT_PAIRS_COUNT, MPI_INT, 0, MPI_COMM_WORLD);

        // Make Children: every send is posted before any receive, so ranks swapping parents cannot deadlock
        int num_requests = 0;
        for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
            int r = reproducer_of(parents[2 * i], parents[2 * i + 1]);
            for (int j = 0; j < 2; j++) {
                int id = parents[2 * i + j];
                if (owner_of(id) == rank && r != rank)
                    MPI_Isend(pop[id - offset].columns_used, (int)pop[id - offset].num_columns_used, MPI_UNSIGNED,
                              r, TAG_PARENT + i, MPI_COMM_WORLD, &requests[num_requests++]);
            }
        }
        for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
            int pa = parents[2 * i], pb = parents[2 * i + 1];
            if (reproducer_of(pa, pb) != rank) continue;

            const SCPSolution* a = (owner_of(pa) == rank) ? &pop[pa - offset] : &received_parent;
            const SCPSolution* b = (owner_of(pb) == rank) ? &pop[pb - offset] : &received_parent;
            if (a == &received_parent)
                recv_solution(&received_parent, col_buffer, owner_of(pa), TAG_PARENT + i, instance);
            if (b == &received_parent)
                recv_solution(&received_parent, col_buffer, owner_of(pb), TAG_PARENT + i, instance);

            // Mutate Children and local search on the new generation, by the same rank
            crossover(&children[i], a, b, instance);
            if (mutate[i])
                mutation(&children[i], instance, &seed);
            improve(&children[i], instance);

            if (rank != 0)
                send_solution(&children[i], 0, TAG_CHILD + i);
        }
        MPI_Waitall(num_requests, requests, MPI_STATUSES_IGNORE);

        // The manager gathers the complete children
        if (rank == 0) {
            for (int i = 0; i < PARENT_PAIRS_COUNT; i++) {
                int r = reproducer_of(parents[2 * i], parents[2 * i + 1]);
                if (r != 0)
                    recv_solution(&children[i], col_buffer, r, TAG_CHILD + i, instance);
                update_best(best, &children[i], instance);
            }
        }

        // Elitism: global k best by a merge tree, then the first non-elite slots (in id order) get the children
        int elite_len = elite_tree(elite, elite_size, pop, n_local, offset);
        if (rank == 0) {
            memset(is_elite, 0, POPULATION_SIZE * sizeof(bool_uchar));
            for (int e = 0; e < elite_len; e++)
                is_elite[elite[e].id] = 1;
            int next = 0;
            for (int id = 0; id < POPULATION_SIZE && next < PARENT_PAIRS_COUNT; id++)
                if (!is_elite[id]) slots[next++] = id;
            for (; next < PARENT_PAIRS_COUNT; next++)
                slots[next] = -1;
        }
        MPI_Bcast(slots, PARENT_PAIRS_COUNT, MPI_INT, 0, MPI_COMM_WORLD);

        for (int j = 0; j < PARENT_PAIRS_COUNT; j++) {
            if (slots[j] < 0) continue;
            int owner = owner_of(slots[j]);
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
    for (int i = 0; i < PARENT_PAIRS_COUNT; i++)
        scp_solution_free(&children[i]);
    scp_solution_free(&received_parent);
    free(pop);
    free(children);
    free(col_buffer);
    free(elite);
    free(is_elite);
}
