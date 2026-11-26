#!/bin/sh
# motor_test.sh - PTZ diagnostic for the GP5 gv_step_motor.ko driver.
#
# gv_step_motor is a MISC char device driven by INTEGER ioctl commands (the
# module's ioctl dispatch switches on cmd 0..10 via a jump table at .ko 0x61c;
# string handlers: gv_motor_step / gv_motor_speed / gv_motor_status /
# zero_point). The exact per-command arg struct (motor_index, steps, dir,
# speed) still needs confirming on hardware - this script reports what the
# driver exposes so we can finish the ioctl map live (telnet).
#
# Usage: motor_test.sh            # report module + device state
#        motor_test.sh load       # insmod the driver (board-default GPIO seq)

MOTOR_KO=/app/drivers/gv_step_motor.ko

if [ "$1" = "load" ]; then
    grep -q gv_step_motor /proc/modules || insmod $MOTOR_KO
    sleep 1
fi

echo "=== gv_step_motor module ==="
grep gv_step_motor /proc/modules || echo "NOT loaded (run: motor_test.sh load)"

echo "=== motor misc device ==="
ls -l /dev/*motor* 2>/dev/null || echo "no /dev/*motor* node"
echo "--- misc devices ---"
cat /proc/misc 2>/dev/null

echo "=== dmesg (motor/gpio) ==="
dmesg 2>/dev/null | grep -iE 'motor|gv_motor|gpio seq' | tail -15

echo
echo "Next: confirm the ioctl arg struct on hardware. The 11 commands (0-10)"
echo "map to step/speed/status/zero_point; test each over telnet with a small"
echo "C ioctl helper before trusting pan/tilt motion."
