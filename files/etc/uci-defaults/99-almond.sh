#!/bin/sh
# Default settings for Securifi Almond 3S
uci set network.lan.ipaddr="192.168.11.1"
uci set system.@system[0].hostname="Almond"
uci set system.@system[0].timezone="MSK-3"
uci set system.@system[0].zonename="Europe/Moscow"
uci commit
