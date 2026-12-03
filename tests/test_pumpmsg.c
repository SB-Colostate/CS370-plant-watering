/* hub <-> pumpd message checks: every field the receiver relies on is checked, both directions. */
#include <string.h>

#include "actuator/pump.h"
#include "pumpd/pumpmsg.h"
#include "unit.h"

#define OK(m, from_hub) CHECK(pumpmsg_check(&(m), sizeof(m), (from_hub)) == NULL)
#define BAD(m, from_hub) CHECK(pumpmsg_check(&(m), sizeof(m), (from_hub)) != NULL)

static void test_valid_messages(void)
{
    struct pumpmsg m = pumpmsg_make(PM_HELLO, 0, 1234);
    OK(m, 1);
    m = pumpmsg_make(PM_START, 7, 20000);
    OK(m, 1);
    m = pumpmsg_make(PM_START, 7, 0); /* a bad dose is pump control's to refuse, not dropped */
    OK(m, 1);
    m = pumpmsg_make(PM_STOP, 8, 0);
    OK(m, 1);
    m = pumpmsg_make(PM_ALIVE, 0, 0);
    OK(m, 1);
    m = pumpmsg_make(PM_STOPPED, 7, 20000);
    m.why = PUMP_END_DOSE_DONE;
    m.state = PUMP_OFF;
    OK(m, 0);
    m = pumpmsg_make(PM_REJECT, 0, PM_REJ_BUSY);
    OK(m, 0);
}

static void test_wrong_length_magic_version_padding(void)
{
    struct pumpmsg m = pumpmsg_make(PM_ALIVE, 0, 0);
    CHECK(pumpmsg_check(&m, sizeof m - 1, 1) != NULL);
    CHECK(pumpmsg_check(&m, sizeof m + 1, 1) != NULL);
    CHECK(pumpmsg_check(&m, 0, 1) != NULL);
    m.magic ^= 1;
    BAD(m, 1);
    m = pumpmsg_make(PM_ALIVE, 0, 0);
    m.version = PUMPMSG_VERSION + 1;
    BAD(m, 1);
    m = pumpmsg_make(PM_ALIVE, 0, 0);
    m.pad = 1;
    BAD(m, 1);
}

static void test_direction_and_fields(void)
{
    struct pumpmsg m = pumpmsg_make(PM_STARTED, 1, 0);
    BAD(m, 1); /* a hub can't send pumpd's messages */
    m = pumpmsg_make(PM_START, 1, 1000);
    BAD(m, 0); /* ...nor the other way */
    m = pumpmsg_make(99, 0, 0);
    BAD(m, 1);
    BAD(m, 0);
    m = pumpmsg_make(PM_HELLO, 0, 0);
    BAD(m, 1); /* HELLO must carry a pid */
    m = pumpmsg_make(PM_STOP, 1, 5);
    BAD(m, 1);
    m = pumpmsg_make(PM_ALIVE, 0, 0);
    m.why = 1;
    BAD(m, 1);
    m = pumpmsg_make(PM_STOPPED, 1, 0);
    m.why = PUMP_END_REFUSED + 1;
    BAD(m, 0);
    m = pumpmsg_make(PM_STOPPED, 1, 0);
    m.state = PUMP_FAULT + 1;
    BAD(m, 0);
}

int main(void)
{
    RUN(test_valid_messages);
    RUN(test_wrong_length_magic_version_padding);
    RUN(test_direction_and_fields);
    return unit_done("test_pumpmsg");
}
