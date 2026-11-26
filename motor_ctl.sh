#!/bin/sh
# motor_ctl — PTZ control wrapper for the GP5.
# Sends commands to ptz_daemon via /tmp/ptz_cmd.
# Falls back to motor_ctl_raw if daemon is not running.
#
# Usage:
#   motor_ctl pan  <deg>              pan to absolute angle (0-355)
#   motor_ctl tilt <deg>              tilt to absolute angle (0-85)
#   motor_ctl home                    home both motors
#   motor_ctl pos                     print current position
#   motor_ctl step <m> <dir> <steps>  raw step command
#   motor_ctl status <motor>          motor status (needs daemon running)

PIPE=/tmp/ptz_cmd
POS=/tmp/ptz_pos

if [ $# -lt 1 ]; then
    echo "usage: motor_ctl pan|tilt|home|pos|step|status ..."
    exit 1
fi

CMD=$1

# pos: just cat the position file
if [ "$CMD" = "pos" ]; then
    cat $POS 2>/dev/null || echo "ptz_daemon not running or not homed yet"
    exit 0
fi

# check daemon is running
if [ ! -p "$PIPE" ]; then
    echo "ptz_daemon pipe not found — daemon not running"
    echo "start it: busybox setsid /app/bin/ptz_daemon > /var/log/ptz_daemon.log 2>&1 &"
    exit 1
fi

case "$CMD" in
    pan)
        [ -z "$2" ] && { echo "usage: motor_ctl pan <deg 0-355>"; exit 1; }
        echo "pan $2" > $PIPE
        sleep 1
        cat $POS
        ;;
    tilt)
        [ -z "$2" ] && { echo "usage: motor_ctl tilt <deg 0-85>"; exit 1; }
        echo "tilt $2" > $PIPE
        sleep 1
        cat $POS
        ;;
    home)
        echo "home" > $PIPE
        echo "homing... (watch camera, ~10s)"
        sleep 12
        cat $POS
        ;;
    step)
        [ -z "$4" ] && { echo "usage: motor_ctl step <motor> <dir> <steps>"; exit 1; }
        echo "step $2 $3 $4" > $PIPE
        sleep 2
        cat $POS
        ;;
    status)
        [ -z "$2" ] && { echo "usage: motor_ctl status <motor>"; exit 1; }
        cat $POS 2>/dev/null || echo "no position data"
        ;;
    dump)
        echo "dump" > $PIPE
        echo "check dmesg for output"
        ;;
    *)
        echo "unknown command: $CMD"
        exit 1
        ;;
esac
