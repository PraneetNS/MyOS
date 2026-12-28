/* team.h - which run of an agent this is, and which agent stands at the top of its team */
#ifndef MYOS_TEAM_H
#define MYOS_TEAM_H

#include <stdbool.h>
#include <agent.h>

/* The kernel reuses agent ids. The pid that created the agent tells the runs apart. */
typedef struct {
    int id, owner;
} who_t;

static inline bool who_same(who_t a, who_t b) {
    return a.id == b.id && a.owner == b.owner;
}

/* self is filled with the agent itself, top with the agent at the top. The user is id 0. */
static inline bool team_of(int agent, agent_info_t* self, agent_info_t* top) {
    if (agent <= 0 || agent_info(agent, self) != 0) return false;
    *top = *self;
    static agent_info_t up;
    for (int i = 0; i < AGENT_MAX_DEPTH && top->parent_agent_id > 0 && agent_info(top->parent_agent_id, &up) == 0; i++)
        *top = up;
    return true;
}

static inline who_t who_of(const agent_info_t* a) {
    return (who_t){ a->id, a->owner_pid };
}

#endif
