#!/usr/bin/env python3
"""Encode a private one-boot request offline; never opens USB, a device or the network."""
from __future__ import annotations
import argparse
import ipaddress
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
import zlib

FIELDS={'wifi_ssid','wifi_pass','vin','mqtt_uri','syslog_uri','ota_channel'}
OPTIONAL_FIELDS={'mqtt_user','mqtt_pass'}


def private_read(path: Path, cap: int) -> bytes:
    # Do not follow links or accept shared group/world-readable credential/request material.
    descriptor=os.open(path,os.O_RDONLY|os.O_NOFOLLOW)
    try:
        info=os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.getuid() or info.st_mode&0o077 or info.st_size>cap:
            raise ValueError('input must be a bounded owner-only regular file')
        raw=b''
        while len(raw)<=cap:
            part=os.read(descriptor,min(1024,cap+1-len(raw)))
            if not part:break
            raw+=part
        if len(raw)>cap:raise ValueError('input exceeds its bound')
        return raw
    finally:os.close(descriptor)


def unique_object(pairs):
    out={}
    for key,value in pairs:
        if key in out:raise ValueError('duplicate JSON field')
        out[key]=value
    return out


def text(value,limit):
    if type(value) is not str:raise ValueError('configuration requires explicit text values')
    raw=value.encode('utf-8','strict')
    if len(raw)>limit or any(c<32 or c==127 for c in raw):raise ValueError('invalid configuration text')
    return raw


def vin(value):
    raw=text(value,17)
    if len(raw)!=17 or any(chr(c) not in 'ABCDEFGHJKLMNPRSTUVWXYZ0123456789' for c in raw):
        raise ValueError('invalid owner-confirmed VIN')
    return raw


def service_target(value, *, mqtt):
    """Match the firmware's repair-time MQTT and Syslog predicates before encoding."""
    raw = text(value, 64)
    if not raw:
        return raw
    if b' ' in raw:
        raise ValueError('invalid service address')
    authority = raw
    has_scheme = b'://' in raw
    if has_scheme:
        scheme, authority = raw.split(b'://', 1)
        if not mqtt or scheme.lower() not in (b'mqtt', b'mqtts'):
            raise ValueError('invalid service scheme')
    if mqtt:
        if any(c in authority for c in b'/?#@'):
            raise ValueError('invalid MQTT authority')
        if not authority:
            raise ValueError('invalid service host or port')
        if authority.startswith(b'['):
            close = authority.find(b']')
            if close <= 1:
                raise ValueError('invalid MQTT host')
            host = authority[:close + 1]
            rest = authority[close + 1:]
            if not rest:
                if not has_scheme:
                    raise ValueError('invalid service host or port')
            else:
                if not rest.startswith(b':'):
                    raise ValueError('invalid MQTT host')
                port = rest[1:]
                if not (1 <= len(port) <= 5 and port.isdigit() and 1 <= int(port) <= 65535):
                    raise ValueError('invalid service host or port')
            address, scoped, zone = host[1:-1].partition(b'%')
            if scoped and not re.fullmatch(rb'[A-Za-z0-9._~%\-]+', zone):
                raise ValueError('invalid MQTT IPv6 zone')
            ipaddress.IPv6Address(address.decode('ascii'))
            return raw
        host, separator, port = authority.rpartition(b':')
        if not separator:
            if not has_scheme:
                raise ValueError('invalid service host or port')
            host = authority
        elif not (host and 1 <= len(port) <= 5 and port.isdigit() and 1 <= int(port) <= 65535):
            raise ValueError('invalid service host or port')
        if not re.fullmatch(rb'[A-Za-z0-9.-]+', host):
            raise ValueError('invalid MQTT host')
        return raw
    host, separator, port = authority.rpartition(b':')
    if not separator:
        host = authority
    elif not (host and 1 <= len(port) <= 5 and port.isdigit() and 1 <= int(port) <= 65535):
        raise ValueError('invalid service host or port')
    # Match the dashboard's ECMAScript whitespace, including BOM and Unicode space separators.
    if b'/' in host or b':' in host or re.search(
            r'[\u00a0\u1680\u2000-\u200a\u2028\u2029\u202f\u205f\u3000\ufeff]', value):
        raise ValueError('invalid syslog host')
    return raw


def blob(config):
    if type(config) is not dict or not FIELDS.issubset(config) or not set(config).issubset(FIELDS | OPTIONAL_FIELDS):
        raise ValueError('complete exact configuration required')
    ssid=text(config['wifi_ssid'],32);password=text(config['wifi_pass'],64)
    if not ssid and password:raise ValueError('unconfigured WiFi must have empty password')
    if password and not (8<=len(password)<=63 or len(password)==64 and
                        all(chr(c) in '0123456789abcdefABCDEF' for c in password)):
        raise ValueError('invalid WiFi password form')
    if type(config['ota_channel']) is not int or config['ota_channel'] not in (0,1):
        raise ValueError('explicit release/dev channel required')
    mqtt_uri = service_target(config['mqtt_uri'], mqtt=True)
    mqtt_user = text(config.get('mqtt_user', ''), 64)
    mqtt_pass = text(config.get('mqtt_pass', ''), 128)
    has_auth = bool(mqtt_user or mqtt_pass)
    if not mqtt_uri and has_auth:
        raise ValueError('MQTT credentials require a broker')
    if mqtt_pass and not mqtt_user:
        raise ValueError('MQTT password requires a username')
    if has_auth and mqtt_uri.lower().startswith(b'mqtt://'):
        raise ValueError('MQTT authentication requires TLS (mqtts://)')
    def field(raw):return struct.pack('<H',len(raw))+raw
    # Mirror of adaptive TKC1 v1/v2 codec: v1 when mqtt_user & mqtt_pass are empty, v2 otherwise.
    version = b'\x02' if has_auth else b'\x01'
    raw=b'TKC1'+version+field(ssid)+field(password)+field(b'')+field(b'')
    raw+=bytes([4|(8 if config['ota_channel'] else 0)])
    raw += field(vin(config['vin']))
    raw += field(mqtt_uri)
    raw += field(service_target(config['syslog_uri'], mqtt=False))
    if has_auth:
        raw += field(mqtt_user)
        raw += field(mqtt_pass)
    raw+=struct.pack('<I',zlib.crc32(raw)&0xffffffff)
    if len(raw)>768:raise ValueError('replacement exceeds existing codec buffer')
    return raw


def encode(owner,info):
    expected={'schema','ownerConfirmedKnownIdentity','expectedBoardMac','knownPublicKeyHex','knownVin','config'}
    if type(owner) is not dict or set(owner)!=expected or type(owner['schema']) is not int or owner['schema']!=1 or \
       owner['ownerConfirmedKnownIdentity'] is not True:
        raise ValueError('explicit independently known identity authority required')
    if len(info)!=108 or info[:5]!=b'TKCR1':raise ValueError('invalid maintenance INFO frame')
    mac=owner['expectedBoardMac'];point=owner['knownPublicKeyHex']
    if type(mac) is not str or len(mac)!=17 or any(mac[i]!=':' for i in (2,5,8,11,14)) or \
       type(point) is not str or len(point)!=130:
        raise ValueError('full independent board/key authority required')
    board=bytes.fromhex(mac.replace(':',''));public=bytes.fromhex(point)
    if len(board)!=6 or len(public)!=65 or public[0]!=4 or board!=info[5:11] or public!=info[11:76]:
        raise ValueError('maintenance board/key differs from independent authority')
    known=vin(owner['knownVin'])
    config=owner['config']
    replacement=blob(config)
    if known!=vin(config['vin']):raise ValueError('replacement VIN differs from confirmed existing VIN')
    payload=b'\x01'+board+public+info[76:108]+known+struct.pack('<H',len(replacement))+replacement
    size=7+len(payload)+4
    frame=b'TKAP1'+struct.pack('<H',size)+payload
    return frame+struct.pack('<I',zlib.crc32(frame)&0xffffffff)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--owner-file',type=Path,required=True)
    parser.add_argument('--info-file',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    owner=json.loads(private_read(args.owner_file,4096).decode('utf-8','strict'),object_pairs_hook=unique_object)
    frame=encode(owner,private_read(args.info_file,108))
    # Exclusive creation; never overwrite or expose credentials in a shared file/console.
    descriptor=os.open(args.output,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600)
    try:
        view=memoryview(frame)
        while view:
            written=os.write(descriptor,view)
            if written<=0:raise OSError('private request write failed')
            view=view[written:]
        os.fsync(descriptor)
    finally:os.close(descriptor)
    print('Private request encoded. No USB/device operation performed.')


if __name__=='__main__':
    try:main()
    except (OSError,ValueError,UnicodeError,KeyError,TypeError):
        print('Request refused; check protected inputs and complete known-identity configuration.',file=sys.stderr)
        raise SystemExit(1)
