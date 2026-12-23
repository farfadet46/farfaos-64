/* USB: where a device behind hubs is, what a mouse says of its reports; and
 * the kernel's side of a faulty program (pure parts, no device needed). */
#include "kernel/test/test.h"
#include "kernel/drivers/usb_core.h"
#include "kernel/drivers/usb_hid_report.h"
#include "kernel/mm/kimage.h"
#include "kernel/nt/ssdt.h"
#include "kernel/sched/task.h"
#include "libc/string.h"

static void test_usb_where(void)
{
    static struct xhci_device hub, leaf;
    struct usb_where w;

    memset(&hub, 0, sizeof hub);
    memset(&leaf, 0, sizeof leaf);
    hub.port = 7; hub.speed = USB_SPEED_HIGH; hub.slot_id = 3;
    TEST_ASSERT_EQ(usb_where_below(&hub, 4, USB_SPEED_LOW, &w), 0, "a keyboard on a hub");
    TEST_ASSERT(w.root_port == 7 && w.route == 4 && w.depth == 1 && w.hub == &hub && w.hub_port == 4, "its place");
    TEST_ASSERT(w.tt_slot == 3 && w.tt_port == 4, "the high speed hub translates");
    TEST_ASSERT(usb_where_below(&hub, 4, USB_SPEED_HIGH, &w) == 0 && !w.tt_slot && !w.tt_port, "no translation");
    leaf.port = 7; leaf.speed = USB_SPEED_FULL; leaf.route = 4; leaf.depth = 1; leaf.slot_id = 5;
    leaf.tt_slot = 3; leaf.tt_port = 4;
    TEST_ASSERT(usb_where_below(&leaf, 2, USB_SPEED_FULL, &w) == 0 && w.route == 0x24 && w.depth == 2 &&
                w.tt_slot == 3 && w.tt_port == 4, "behind two hubs: the first one translates");
    leaf.depth = USB_MAX_HUB_DEPTH;
    TEST_ASSERT_EQ(usb_where_below(&leaf, 1, USB_SPEED_FULL, &w), -1, "too deep");
    TEST_ASSERT(usb_where_below(&hub, 0, USB_SPEED_FULL, &w) == -1 && usb_where_below(&hub, 16, 1, &w) == -1,
                "no such port");
}

/* three buttons, X, Y and wheel of 8 bits */
static const uint8_t s_mouse[] = {
    0x05, 1, 0x09, 2, 0xA1, 1, 0x09, 1, 0xA1, 0, 0x05, 9, 0x19, 1, 0x29, 3, 0x15, 0, 0x25, 1, 0x95, 3, 0x75, 1,
    0x81, 2, 0x95, 1, 0x75, 5, 0x81, 3, 0x05, 1, 0x09, 0x30, 0x09, 0x31, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7F,
    0x75, 8, 0x95, 3, 0x81, 6, 0xC0, 0xC0 };
/* a keyboard report 1, then a mouse report 2 with 12-bit movements */
static const uint8_t s_receiver[] = {
    0x05, 1, 0x09, 6, 0xA1, 1, 0x85, 1, 0x05, 7, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 8,
    0x81, 2, 0xC0, 0x05, 1, 0x09, 2, 0xA1, 1, 0x85, 2, 0x09, 1, 0xA1, 0, 0x05, 9, 0x19, 1, 0x29, 16, 0x15, 0,
    0x25, 1, 0x95, 16, 0x75, 1, 0x81, 2, 0x05, 1, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 12, 0x95, 2,
    0x09, 0x30, 0x09, 0x31, 0x81, 6, 0x15, 0x81, 0x25, 0x7F, 0x75, 8, 0x95, 1, 0x09, 0x38, 0x81, 6, 0xC0, 0xC0 };
/* a tablet: positions 0..32767 */
static const uint8_t s_tablet[] = {
    0x05, 1, 0x09, 2, 0xA1, 1, 0x05, 9, 0x19, 1, 0x29, 3, 0x15, 0, 0x25, 1, 0x95, 3, 0x75, 1, 0x81, 2, 0x95, 1,
    0x75, 5, 0x81, 1, 0x05, 1, 0x09, 0x30, 0x09, 0x31, 0x15, 0, 0x26, 0xFF, 0x7F, 0x75, 16, 0x95, 2, 0x81, 2, 0xC0 };

static void test_hid_pointer(void)
{
    struct hid_pointer p;
    struct hid_pointer_event e;
    static const uint8_t m[4] = { 5, 0xFE, 3, 0xFF };
    static const uint8_t r[7] = { 2, 2, 0, 0xFF, 0x2F, 0x00, 1 };
    static const uint8_t t[5] = { 1, 0xFF, 0x7F, 0, 0x40 };

    TEST_ASSERT(hid_pointer_parse(s_mouse, sizeof s_mouse, &p) && !p.absolute && !p.report_id && p.nbuttons == 3 &&
                p.max_bytes == 4, "a mouse");
    TEST_ASSERT(hid_pointer_decode(&p, m, 4, &e) && e.x == -2 && e.y == 3 && e.wheel == -1 && e.buttons == 5,
                "its report");
    TEST_ASSERT(hid_pointer_decode(&p, m, 3, &e) && e.wheel == 0, "the wheel byte may be missing");
    TEST_ASSERT_EQ(hid_pointer_decode(&p, m, 2, &e), 0, "a cut report");
    TEST_ASSERT(hid_pointer_parse(s_receiver, sizeof s_receiver, &p) && p.report_id == 2 && p.x.bits == 12 &&
                p.max_bytes == 7, "a mouse after a keyboard, 12 bits");
    TEST_ASSERT(hid_pointer_decode(&p, r, 7, &e) && e.x == -1 && e.y == 2 && e.wheel == 1 && e.buttons == 2,
                "12-bit movements");
    TEST_ASSERT_EQ(hid_pointer_decode(&p, m, 4, &e), 0, "another report of the same device");
    TEST_ASSERT(hid_pointer_parse(s_tablet, sizeof s_tablet, &p) && p.absolute, "a tablet");
    TEST_ASSERT(hid_pointer_decode(&p, t, 5, &e) && e.x == 32767 && e.y == 16384 && e.buttons == 1, "positions");
    for (uint32_t n = 0; n < sizeof s_receiver; n++) (void)hid_pointer_parse(s_receiver, n, &p);
    TEST_ASSERT_EQ(hid_pointer_parse(s_receiver, 24, &p), 0, "a keyboard alone is no pointer");
    static const uint8_t huge[] = { 0x05, 1, 0x09, 2, 0xA1, 1, 0x09, 0x30, 0x75, 0x20, 0x97, 0xFF, 0xFF, 0xFF, 0xFF,
                                    0x81, 2 };
    TEST_ASSERT_EQ(hid_pointer_parse(huge, sizeof huge, &p), 0, "a count past any report");
}

static void test_service_addresses(void)
{
    TEST_ASSERT(service_kernel_address((uint64_t)(uintptr_t)__kernel_start), "the kernel image");
    TEST_ASSERT(service_kernel_address(0xFFFF888000001000ull), "the direct map");
    TEST_ASSERT(!service_kernel_address(0) && !service_kernel_address(0x800000), "a program's address");
    TEST_ASSERT(!service_kernel_address((uint64_t)-1) && !service_kernel_address(0xFFFFFFFFC0000005ull),
                "a pseudo handle and a status are no addresses");
}

static void quick_task(void)
{
    task_exit(7);
}

/* The process table holds TASK_MAX entries; more processes than that must be
 * able to run one after the other. */
static void test_process_slots(void)
{
    uint32_t ok = 0;

    for (uint32_t i = 0; i < 2u * TASK_MAX; i++) {
        int pid = task_create(quick_task, "quick");
        if (pid <= 0) break;
        if (task_waitpid((uint32_t)pid) == 7) ok++;
    }
    TEST_ASSERT_EQ(ok, 2u * TASK_MAX, "twice the table, one after the other");
}

void test_register_usb_tree(void)
{
    test_suite_register_cat("USB place behind hubs", test_usb_where, TEST_CAT_IPC);
    test_suite_register_cat("HID pointer reports", test_hid_pointer, TEST_CAT_IPC);
    test_suite_register_cat("Addresses a program may pass", test_service_addresses, TEST_CAT_IPC);
    test_suite_register_cat("Process slots are reused", test_process_slots, TEST_CAT_SCHED);
}
