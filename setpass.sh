#!/bin/bash
# Set the technician web password (http://localhost:8090). No restart needed.
# Usage: bash ~/interceptor-qnx/setpass.sh
QNX_IP=${QNX_IP:-192.168.122.158}
ssh -t qnxuser@$QNX_IP /data/home/qnxuser/interceptor --set-password
