#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define PAGE_SIZE 4096
#define PAGE_TABLE_ENTRIES (1 << 19)

typedef struct
{
    int valid;
    int physical_page;
} PageTableEntry;

PageTableEntry *page_tables[3] = {NULL, NULL, NULL};
int total_physical_pages = 0;
unsigned long long page_table_hits = 0;
unsigned long long pages_from_free = 0;

// Ana: track page-table entries used throughout each trace.
unsigned char *ever_mapped[3] = {NULL, NULL, NULL};
unsigned long long used_entries[3] = {0, 0, 0};

// calculate page faults and cache cleaning

typedef struct
{
    int occupied;
    int process_id;
    unsigned int virtual_page;
} PhysicalPageOwner;

PhysicalPageOwner *physical_page_owners = NULL;

int *free_page_stack = NULL;
int free_page_count = 0;
int system_page_count = 0;
int next_victim_page = 0;

unsigned long long total_page_faults = 0;
unsigned long long cache_invalidation_requests = 0;

unsigned long long total_cycles = 0;
unsigned long long total_instructions = 0;
unsigned long long total_instruction_bytes = 0;
unsigned long long total_src_dst_bytes = 0;

// cache module can register this function later
void (*cache_invalidator)(int physical_page) = NULL;

void set_cache_invalidator(void (*callback)(int))
{
    cache_invalidator = callback;
}

void invalidate_page_cache(int physical_page)
{
    if (cache_invalidator != NULL)
    {
        cache_invalidator(physical_page);
        cache_invalidation_requests++;
    }
}


// Each cache block represents one cache line (not one byte).
typedef struct
{
    int valid;
    int ever_used;
    unsigned int tag;
} CacheBlock;

CacheBlock *cache_blocks = NULL;
int *next_cache_way = NULL;
int cache_block_size = 0;
int cache_associativity = 0;
int cache_num_sets = 0;
int cache_random_replacement = 0;

unsigned long long total_cache_accesses = 0;
unsigned long long cache_hits = 0;
unsigned long long cache_misses = 0;
unsigned long long compulsory_misses = 0;
unsigned long long conflict_misses = 0;
unsigned long long used_cache_blocks = 0;

int initialize_cache(int num_blocks, int block_size, int associativity, int random_replacement)
{
    if (num_blocks <= 0 || block_size <= 0 || associativity <= 0 ||
        num_blocks % associativity != 0)
    {
        return 0;
    }

    cache_blocks = calloc((size_t)num_blocks, sizeof(CacheBlock));
    cache_num_sets = num_blocks / associativity;
    next_cache_way = calloc((size_t)cache_num_sets, sizeof(int));

    if (cache_blocks == NULL || next_cache_way == NULL)
    {
        free(cache_blocks);
        free(next_cache_way);
        cache_blocks = NULL;
        next_cache_way = NULL;
        return 0;
    }

    cache_block_size = block_size;
    cache_associativity = associativity;
    cache_random_replacement = random_replacement;
    return 1;
}

void access_cache_block(uint32_t physical_address)
{
    unsigned int block_number = physical_address / cache_block_size;
    unsigned int set_index = block_number % cache_num_sets;
    unsigned int tag = block_number / cache_num_sets;
    int first_way = set_index * cache_associativity;
    int empty_way = -1;

    total_cache_accesses++;

    for (int way = 0; way < cache_associativity; way++)
    {
        CacheBlock *block = &cache_blocks[first_way + way];

        if (block->valid && block->tag == tag)
        {
            cache_hits++;
            total_cycles++;  // cache hit = 1 cycle
            return;
        }

        if (!block->valid && empty_way == -1)
        {
            empty_way = way;
        }
    }

    cache_misses++;
    total_cycles += 4 * ((cache_block_size + 3) / 4);

    int selected_way;
    if (empty_way != -1)
    {
        compulsory_misses++;
        selected_way = empty_way;
    }
    else
    {
        conflict_misses++;
        if (cache_random_replacement)
        {
            selected_way = rand() % cache_associativity;
        }
        else
        {
            selected_way = next_cache_way[set_index];
        }
    }

    CacheBlock *block = &cache_blocks[first_way + selected_way];
    if (!block->ever_used)
    {
        block->ever_used = 1;
        used_cache_blocks++;
    }
    block->valid = 1;
    block->tag = tag;

    if (!cache_random_replacement)
    {
        next_cache_way[set_index] = (selected_way + 1) % cache_associativity;
    }
}

// A page can be freed or replaced; old physical cache entries must be invalidated.
void invalidate_cache_page(int physical_page)
{
    uint64_t page_start = (uint64_t)physical_page * PAGE_SIZE;

    for (uint64_t address = page_start; address < page_start + PAGE_SIZE;
         address += cache_block_size)
    {
        unsigned int block_number = (unsigned int)(address / cache_block_size);
        unsigned int set_index = block_number % cache_num_sets;
        unsigned int tag = block_number / cache_num_sets;
        int first_way = set_index * cache_associativity;

        for (int way = 0; way < cache_associativity; way++)
        {
            CacheBlock *block = &cache_blocks[first_way + way];
            if (block->valid && block->tag == tag)
            {
                block->valid = 0;
            }
        }
    }
}

void cleanup_cache(void)
{
    free(cache_blocks);
    free(next_cache_way);
    cache_blocks = NULL;
    next_cache_way = NULL;
}

int initialize_physical_pages(int total_pages, int system_pages)
{
    if (total_pages <= 0 ||
        system_pages < 0 ||
        system_pages >= total_pages)
    {
        return 0;
    }

    physical_page_owners =
        calloc((size_t)total_pages, sizeof(PhysicalPageOwner));

    free_page_stack =
        malloc((size_t)total_pages * sizeof(int));

    if (physical_page_owners == NULL || free_page_stack == NULL)
    {
        free(physical_page_owners);
        free(free_page_stack);
        physical_page_owners = NULL;
        free_page_stack = NULL;
        return 0;
    }

    system_page_count = system_pages;
    next_victim_page = system_pages;
    free_page_count = 0;

    // add all user-available physical pages to the free pool
    for (int p = total_pages - 1; p >= system_pages; p--)
    {
        free_page_stack[free_page_count++] = p;
    }

    return 1;
}

int allocate_physical_page(int process_id, unsigned int virtual_page)
{
    if (physical_page_owners == NULL ||
        process_id < 0 || process_id >= 3 ||
        free_page_count == 0)
    {
        return -1;
    }

    int page = free_page_stack[--free_page_count];

    physical_page_owners[page].occupied = 1;
    physical_page_owners[page].process_id = process_id;
    physical_page_owners[page].virtual_page = virtual_page;

    return page;
}

int handle_page_fault(int process_id, unsigned int virtual_page)
{
    if (physical_page_owners == NULL ||
        process_id < 0 || process_id >= 3 ||
        free_page_count != 0)
    {
        return -1;
    }

    int user_pages = total_physical_pages - system_page_count;

    for (int attempt = 0; attempt < user_pages; attempt++)
    {
        int victim = next_victim_page++;

        if (next_victim_page >= total_physical_pages)
        {
            next_victim_page = system_page_count;
        }

        if (!physical_page_owners[victim].occupied)
        {
            continue;
        }

        int old_process =
            physical_page_owners[victim].process_id;

        unsigned int old_virtual_page =
            physical_page_owners[victim].virtual_page;

        page_tables[old_process][old_virtual_page].valid = 0;

        invalidate_page_cache(victim);

        physical_page_owners[victim].process_id = process_id;
        physical_page_owners[victim].virtual_page = virtual_page;

        total_page_faults++;
        total_cycles += 100;

        return victim;
    }

    return -1;
}

void release_process_pages(int process_id)
{
    if (physical_page_owners == NULL ||
        process_id < 0 || process_id >= 3)
    {
        return;
    }

    for (int p = system_page_count; p < total_physical_pages; p++)
    {
        if (!physical_page_owners[p].occupied ||
            physical_page_owners[p].process_id != process_id)
        {
            continue;
        }

        unsigned int vpn = physical_page_owners[p].virtual_page;

        page_tables[process_id][vpn].valid = 0;

        invalidate_page_cache(p);

        physical_page_owners[p].occupied = 0;
        free_page_stack[free_page_count++] = p;
    }
}

void cleanup_physical_pages(void)
{
    free(physical_page_owners);
    free(free_page_stack);

    physical_page_owners = NULL;
    free_page_stack = NULL;
    free_page_count = 0;
}

int setup_page_tables(int count, int num_physical_pages, int num_system_pages)
{
    (void)num_system_pages;
    total_physical_pages = num_physical_pages;

    // Each trace file represents a process with its own page table
    for (int i = 0; i < count; i++)
    {
        page_tables[i] = calloc(PAGE_TABLE_ENTRIES, sizeof(PageTableEntry));
        ever_mapped[i] = calloc(PAGE_TABLE_ENTRIES, sizeof(unsigned char));

        if (page_tables[i] == NULL || ever_mapped[i] == NULL)
        {
            printf("Error. Could not allocate the page table for process %d\n", i);
            return -1;
        }
    }

    return 0;
}

void free_process(int a)
{
    release_process_pages(a);
}

int process_memory_access(int a, unsigned int v, int c)
{
    if (c <= 0)
    {
        return 0;
    }

    unsigned int first_page = v / PAGE_SIZE;
    uint64_t end_address = (uint64_t)v + (uint64_t)c - 1;

    if (end_address > UINT32_MAX)
    {
        fprintf(stderr, "Error. Access exceeds 32-bit address space.\n");
        exit(1);
    }

    uint64_t last_page = end_address / PAGE_SIZE;

    // access may span two virtual pages
    for (uint64_t i = first_page; i <= last_page; i++)
    {
        if (i >= PAGE_TABLE_ENTRIES)
        {
            printf("Error. Virtual address is outside the supported page table.\n");
            exit(1);
        }

        if (page_tables[a][i].valid == 1)
        {
            // existing virtual page mapping
            page_table_hits++;
        }
        else
        {
            //  try an available physical page first
            int physical_page = allocate_physical_page(a, i);

            if (physical_page >= 0)
            {
                pages_from_free++;
            }
            else
            {
                // if no free pages: replace an occupied page
                physical_page = handle_page_fault(a, i);

                if (physical_page < 0)
                {
                    fprintf(stderr, "Error. Page replacement failed.\n");
                    exit(1);
                }
            }

            // Count each unique virtual page only once, even if evicted/reloaded
            if (!ever_mapped[a][i])
            {
                ever_mapped[a][i] = 1;
                used_entries[a]++;
            }

            page_tables[a][i].physical_page = physical_page;
            page_tables[a][i].valid = 1;
        }
        // Processing each page immediately also handles accesses crossing pages.
        uint64_t page_start = i * PAGE_SIZE;
        uint64_t start = (v > page_start) ? v : page_start;
        uint64_t end = ((uint64_t)v + c < page_start + PAGE_SIZE)
                           ? (uint64_t)v + c : page_start + PAGE_SIZE;
        uint64_t physical_start =
            (uint64_t)page_tables[a][i].physical_page * PAGE_SIZE +
            (start - page_start);

        // Every distinct block crossed counts as another access, not every byte.
        uint64_t first_block = physical_start / cache_block_size;
        uint64_t last_block = (physical_start + (end - start) - 1) / cache_block_size;

        for (uint64_t block = first_block; block <= last_block; block++)
        {
            access_cache_block((uint32_t)(block * cache_block_size));
        }
    }

    return 0;
}
void run_simulation(char *files[], int count, int inst_per_time)
{
    FILE *fp[3];
    int file_completed[3] = {0, 0, 0};
    int active_processes = count;

    // Open all files
    for (int i = 0; i < count; i++)
    {
        fp[i] = fopen(files[i], "r");

        if (fp[i] == NULL)
        {
            printf("Error. Could not open the file %s\n", files[i]);
            exit(1);
        }
    }

    char line1[256];
    char line2[256];
    int current_process = 0;

    while (active_processes > 0)
    {
        if (file_completed[current_process] == 0)
        {
            int inst_count = 0;

            while (inst_per_time == -1 || inst_count < inst_per_time)
            {
                // Skip empty lines before reading an instruction
                char *result;

                do
                {
                    result = fgets(line1, sizeof(line1), fp[current_process]);
                }
                while (result != NULL && strncmp(line1, "EIP", 3) != 0);

                // Check if we have already read all the lines of a file
                if (result == NULL || fgets(line2, sizeof(line2), fp[current_process]) == NULL)
                {
                    file_completed[current_process] = 1;
                    fclose(fp[current_process]);
                    active_processes--;
                    free_process(current_process);
                    break;
                }                

                int inst_length;
                unsigned int start_address;
                unsigned int destM;
                char destval[16];
                unsigned int srcM;
                char srcval[16];

                if (sscanf(line1, "EIP (%d): %x", &inst_length, &start_address) == 2)
                {
                    total_instructions++;
                    total_instruction_bytes += inst_length;
                    total_cycles += 2;
                    process_memory_access(current_process, start_address, inst_length);
                }
                if (sscanf(line2, "dstM: %x %s srcM: %x %s", &destM, destval, &srcM, srcval) == 4)
                {
                    if (destM != 0 && strcmp(destval, "--------") != 0)
                    {
                        total_src_dst_bytes += 4;
                        total_cycles += 1;
                        process_memory_access(current_process, destM, 4);
                    }
                    if (srcM != 0 && strcmp(srcval, "--------") != 0)
                    {
                        total_src_dst_bytes += 4;
                        total_cycles += 1;
                        process_memory_access(current_process, srcM, 4);
                    }
                }

                inst_count++;
            }
        }
        // Each process take a turn
        current_process = (current_process + 1) % count;
    }
}

int main(int argc, char *argv[])
{
    printf("Cache Simulator - CS 3853 – Team #04\n\n");

    int cache_size_KB = 0;
    int block_size = 0;
    int associativity = 0;
    char rep_policy[15];
    int p_memory_MB = 0;
    double usage = 0.0;
    int inst_per_time = 0;
    char *files[3];
    int count = 0;

    // Parse the arguments

    for (int i = 1; i < argc; i += 2)
    {
        if (i + 1 >= argc)
        {
            printf("Error. Flag %s missing value.\n", argv[i]);
            return 1;
        }

        if (strcmp(argv[i], "-s") == 0)
        {
            cache_size_KB = atoi(argv[i + 1]);
        }
        else if (strcmp(argv[i], "-b") == 0)
        {
            block_size = atoi(argv[i + 1]);
        }
        else if (strcmp(argv[i], "-a") == 0)
        {
            associativity = atoi(argv[i + 1]);
        }
        else if (strcmp(argv[i], "-r") == 0)
        {
            if (strcmp(argv[i + 1], "rr") == 0)
            {
                strcpy(rep_policy, "Round Robin");
            }
            else if (strcmp(argv[i + 1], "rnd") == 0)
            {
                strcpy(rep_policy, "Random");
            }
            else
            {
                printf("Error. Replacement Policy must be either rr or rnd.\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "-p") == 0)
        {
            p_memory_MB = atoi(argv[i + 1]);
        }
        else if (strcmp(argv[i], "-u") == 0)
        {
            usage = atof(argv[i + 1]);
        }
        else if (strcmp(argv[i], "-n") == 0)
        {
            inst_per_time = atoi(argv[i + 1]);
        }
        else if (strcmp(argv[i], "-f") == 0)
        {
            if (count >= 3)
            {
                printf("Error. Maximun of 3 trace files allowed.\n");
                return 1;
            }
            files[count] = argv[i + 1];
            count++;
        }
        else
        {
            printf("Error. Invalid argument.\n");
            return 1;
        }
    }

    // Print trace files
    printf("Trace File(s):\n");
    for (int i = 0; i < count; i++)
    {
        printf("\t%s\n", files[i]);
    }

    printf("\n");

    // Print input paramenters
    printf("***** Cache Input Parameters *****\n\n");
    printf("%-33s%d KB\n", "Cache Size:", cache_size_KB);
    printf("%-33s%d bytes\n", "Block Size:", block_size);
    printf("%-33s%d\n", "Associativity:", associativity);
    printf("%-33s%s\n", "Replacement Policy:", rep_policy);
    printf("%-33s%d MB\n", "Physical Memory:", p_memory_MB);
    printf("%-33s%.1f%%\n", "Percent Memory Used by System:", usage);
    printf("%-33s%d\n", "Instructions / Time Slice:", inst_per_time);

    // Calculate cache values
    int num_blocks = (cache_size_KB * pow(2, 10)) / block_size;

    int num_rows = num_blocks / associativity;

    int index = log2(num_rows);

    int offset = log2(block_size);

    int total_address_bits = log2(p_memory_MB) + 20;

    int tag = total_address_bits - index - offset;

    int valid = 1;

    int overhead = num_blocks * (tag + valid) / 8;

    int implementation_size = overhead + (cache_size_KB * pow(2, 10));

    double implementation_size_KB = implementation_size / pow(2, 10);

    double cost_per_KB = 0.07;

    double total_cost = implementation_size_KB * cost_per_KB;

    // Print cache calculated values
    printf("\n***** Cache Calculated Values  *****\n\n");
    printf("%-33s%d\n", "Total # Blocks:", num_blocks);
    printf("%-33s%d bits\n", "Tag Size:", tag);
    printf("%-33s%d bits\n", "Index Size:", index);
    printf("%-33s%d\n", "Total # Rows:", num_rows);
    printf("%-33s%d bytes\n", "Overhead Size:", overhead);
    printf("%-33s%.2f KB (%d bytes)\n", "Implementation Memory Size:", implementation_size_KB, implementation_size);
    printf("%-33s$%.2f @ $%.2f per KB\n", "Cost:", total_cost, cost_per_KB);

    // Calculate physical values
    int page_size = pow(2, 12);

    int num_physical_pages = (p_memory_MB * pow(2, 20)) / page_size;

    int num_system_pages = num_physical_pages * (usage / 100);

    int page_table_entry_size = log2(num_physical_pages) + 1;

    int pages_table_entries = pow(2, 19);

    int total_page_table_ram = (pages_table_entries * count * page_table_entry_size) / 8;

    printf("\n***** Psyhical Memory Calculated Values  *****\n\n");
    printf("%-33s%d\n", "Number of Physical Pages: ", num_physical_pages);
    printf("%-33s%d\n", "Number of Pages for System: ", num_system_pages);
    printf("%-33s%d bits\n", "Size of Page Table Entry: ", page_table_entry_size);
    printf("%-33s%d bytes\n", "Total RAM for Page Table: ", total_page_table_ram);

    // Setup the page tables before reading the trace files
    if (setup_page_tables(count, num_physical_pages, num_system_pages) != 0)
    {
        for (int i = 0; i < count; i++)
        {
            free(page_tables[i]);
        }
        return 1;
    }

    if (!initialize_physical_pages(num_physical_pages, num_system_pages))
    {
        fprintf(stderr, "Error. Could not initialize physical pages.\n");

        for (int i = 0; i < count; i++)
        {
            free(page_tables[i]);
        }

        return 1;
    }

    // initialize cache before processing the traces.
    if (!initialize_cache(num_blocks, block_size, associativity, strcmp(rep_policy, "Random") == 0))
    {
        fprintf(stderr, "Error. Could not initialize cache.\n");
        return 1;
    }
    set_cache_invalidator(invalidate_cache_page);

    // Virtual memory simulation
    run_simulation(files, count, inst_per_time);

    // Print the virtual memory results implemented so far
    printf("\n***** VIRTUAL MEMORY SIMULATION RESULTS *****\n\n");
    printf("%-33s%d\n", "Physical Pages Used By SYSTEM:", num_system_pages);
    printf("%-33s%d\n", "Pages Available to User:", num_physical_pages - num_system_pages);
    printf("\n%-33s%llu\n", "Virtual Pages Mapped:",
           page_table_hits + pages_from_free + total_page_faults);

    printf("        ------------------------------\n");
    printf("%-33s%llu\n", "        Page Table Hits:", page_table_hits);
    printf("%-33s%llu\n", "        Pages from Free:", pages_from_free);
    printf("%-33s%llu\n", "        Total Page Faults:", total_page_faults);

    // Milestone #2: report historical page-table usage per process
    // Match assignment example: each process has 512K entries;
    // wasted bytes = total allocated bytes - ceil(used entries * bits / 8).
    printf("\nPage Table Usage Per Process:\n");
    printf("-----------------------------\n");

    unsigned long long table_bytes =
        ((unsigned long long)PAGE_TABLE_ENTRIES * page_table_entry_size) / 8;

    for (int i = 0; i < count; i++)
    {
        unsigned long long used_bytes =
            (used_entries[i] * (unsigned long long)page_table_entry_size + 7) / 8;

        unsigned long long wasted_bytes = table_bytes - used_bytes;

        printf("[%d] %s:\n", i, files[i]);

        printf("        Used Page Table Entries: %llu (%.2f%%)\n",
               used_entries[i],
               100.0 * used_entries[i] / PAGE_TABLE_ENTRIES);

        printf("        Page Table Wasted: %llu bytes\n\n", wasted_bytes);
    }

    cleanup_physical_pages();

    for (int i = 0; i < count; i++)
    {
        free(page_tables[i]);
        free(ever_mapped[i]);
    }

    double cpi = (total_instructions > 0) ? ((double)total_cycles / total_instructions) : 0.0;
    unsigned long long total_addresses = total_instructions + (total_src_dst_bytes / 4);
    unsigned long long total_accesses = total_cache_accesses; // Calculate the total accesses

    // Print cache simulation results
    printf("\n***** CACHE SIMULATION RESULTS *****\n\n");
    printf("%-24s%llu  (%llu addresses)\n", "Total Cache Accesses:", total_accesses, total_addresses);
    printf("%-24s%llu\n", "--- Instruction Bytes:", total_instruction_bytes);
    printf("%-24s%llu\n", "--- SrcDst Bytes:", total_src_dst_bytes);
    printf("%-24s%llu\n", "Cache Hits:", cache_hits);
    printf("%-24s%llu\n", "Cache Misses:", cache_misses);
    printf("%-24s%llu\n", "--- Compulsory Misses:", compulsory_misses);
    printf("%-24s%llu\n", "--- Conflict Misses:", conflict_misses);

    // Print cache hit and miss rate
    printf("\n***** *****  CACHE HIT & MISS RATE:  ***** *****\n\n");
    double hit_rate = total_accesses > 0 ? 100.0 * cache_hits / total_accesses : 0.0;
    double miss_rate = total_accesses > 0 ? 100.0 * cache_misses / total_accesses : 0.0;
    printf("%-24s%.4f%%\n", "Hit Rate:", hit_rate);
    printf("%-24s%.4f%%\n", "Miss Rate:", miss_rate);
    printf("%-24s%.2f Cycles/Instruction  (%llu)\n", "CPI:", cpi, total_instructions);

    // Calculate unused cache values
    unsigned long long unused_cache_blocks = num_blocks - used_cache_blocks;
    double unused_cache_KB = (implementation_size_KB * unused_cache_blocks) / num_blocks;
    double unused_percentage = (100.0 * unused_cache_blocks) / num_blocks;
    double waste = unused_cache_KB * cost_per_KB;
    // Print unused cache values
    printf("%-24s%.2f KB / %.2f KB = %.2f%% Waste: $%.2f/chip\n",
        "Unused Cache Space:", unused_cache_KB,
        implementation_size_KB, unused_percentage, waste);

    printf("%-24s%llu / %d\n",
        "Unused Cache Blocks:", unused_cache_blocks, num_blocks);
    cleanup_cache();
    return 0;
}
