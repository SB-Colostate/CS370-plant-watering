/* hub <-> pumpd messages (owner: Sam). See pumpmsg.h. */
#include "pumpd/pumpmsg.h"

#include "actuator/pump.h"

struct pumpmsg pumpmsg_make(enum pumpmsg_type type, uint32_t seq, uint32_t value)
{
    return (struct pumpmsg){.magic = PUMPMSG_MAGIC, .version = PUMPMSG_VERSION, .type = (uint8_t)type,
                            .seq = seq, .value = value};
}

const char *pumpmsg_check(const struct pumpmsg *m, size_t len, int from_hub)
{
    if (len != sizeof *m)
        return "wrong length";
    if (m->magic != PUMPMSG_MAGIC)
        return "bad magic";
    if (m->version != PUMPMSG_VERSION)
        return "unknown version";
    if (m->pad != 0)
        return "padding not zero";
    if (from_hub) {
        switch (m->type) {
        case PM_HELLO:
            if (m->value == 0)
                return "HELLO without a pid";
            break;
        case PM_START:
            break; /* the dose is pump control's to judge: a bad one is REFUSED, not dropped */
        case PM_STOP:
        case PM_ALIVE:
            if (m->value != 0)
                return "unexpected value";
            break;
        default:
            return "not a hub -> pumpd type";
        }
        if (m->why != 0 || m->state != 0)
            return "why/state set by the hub";
        return NULL;
    }
    switch (m->type) {
    case PM_WELCOME:
    case PM_STARTED:
    case PM_STOPPED:
    case PM_REJECT:
        break;
    default:
        return "not a pumpd -> hub type";
    }
    if (m->why > PUMP_END_REFUSED || m->state > PUMP_FAULT)
        return "why/state out of range";
    return NULL;
}

const char *pumpmsg_type_name(unsigned type)
{
    switch (type) {
    case PM_HELLO: return "HELLO";
    case PM_START: return "START";
    case PM_STOP: return "STOP";
    case PM_ALIVE: return "ALIVE";
    case PM_WELCOME: return "WELCOME";
    case PM_STARTED: return "STARTED";
    case PM_STOPPED: return "STOPPED";
    case PM_REJECT: return "REJECT";
    }
    return "?";
}

const char *pumpmsg_state_name(unsigned state)
{
    switch (state) {
    case PUMP_OFF: return "OFF";
    case PUMP_ON: return "ON";
    case PUMP_FAULT: return "FAULT";
    }
    return "?";
}

const char *pumpmsg_reject_name(unsigned reason)
{
    switch (reason) {
    case PM_REJ_BUSY: return "BUSY";
    case PM_REJ_NOT_OWNER: return "NOT_OWNER";
    case PM_REJ_NO_HELLO: return "NO_HELLO";
    }
    return "?";
}
