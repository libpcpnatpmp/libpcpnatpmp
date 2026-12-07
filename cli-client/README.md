PCP/NAT-PMP CLI client
======================

The command-line interface client app supports sending MAP, PEER and
SADSCP Opcodes (for more information run `pcpnatpmpc -h`). Only one type of
request can be sent per CLI invocation and the type of message is determined
following way:

1.  The MAP message is sent if you provide at least
    internal port of the flow with option -i --internal.

2.  If peer IP or port are set (using -p --peer)
    then PCP client forms and sends PCP message with PEER Opcode.

3.  By providing jitter/loss/delay tolerances via CLI options
    the SADSCP opcode request (if built in) will be created and sent.

CLI options/help
----------------

Addresses are written `address[:port]`; put an IPv6 address in brackets when it has a port, as in `[2001:db8::1]:1234`.

    -h, --help
        Print the option summary and exit.

    -s, --server
        Address[:port] of a PCP server to send the request to. Repeat the
        option for several servers.

    -v, --pcp-version
        Highest protocol version to use with the -s servers that follow it:
        2 or 1 for PCP, 0 for NAT-PMP when the library is built with NAT-PMP
        support.

    -d, --disable-autodiscovery
        Disable auto-discovery, if this option is not present as command line
        argument, the client performs auto-discovery of the PCP server on all
        available interfaces.

    -T, --timeout
        Sets the timeout, for how long should client wait on the response
        from server, in seconds (default 1).

    -f, --fast-return
        Exit as soon as the first PCP response arrives.

    --list-servers
        Probe every PCP and NAT-PMP server, found by auto-discovery or given
        with -s, and print its address, port, protocol version (PCP v1, PCP v2
        or NAT-PMP), state and epoch. Waits until each server answered or the
        timeout (-T) ran out. Makes no mapping, and cannot be combined with
        MAP, PEER or SADSCP options. Exit status: 0 if a server works, 2 if
        none answered, 1 if there is no server.

MAP and PEER options:

    -i, --internal
        Internal address[:port] of the flow. Sends a MAP request, or a PEER
        request together with -p.

    -p, --peer
        Peer address[:port] of the flow. Sends a PEER request.

    -e, --external
        Provide suggested external IP address and port in the PCP request.

    -t, -u, -n
        These three options are used to set the flow’s protocol type:
        --tcp (the default), --udp, or --protocol with a protocol number.

    -l, --lifetime
        Requested lifetime of the mapping in seconds (default 900). A
        lifetime of 0 deletes the mapping.

    --nonce
        Mapping nonce to send, as exactly 24 hex characters, instead of a
        random one.

    -P, --prefer-failure
        Adds the prefer failure option to a MAP request. Needs a suggested
        external port (-e).

    -F, --filter
        Adds filter option to the PCP MAP message, in the form
        [address/prefix]:port, for example [192.0.2.0/24]:80.

    -3, --third-party
        Address of the host to request the mapping for (THIRD_PARTY option).
        It must not be the client's own address.

Flow priority options, in builds made with `./configure --enable-flow-priority` or `cmake -DENABLE_FLOW_PRIORITY=ON`:

    -U, --dscp-up
    -D, --dscp-down
        DSCP values for the FLOW_PRIORITY option of a MAP or PEER request.

SADSCP options, in builds made with `./configure --enable-learn-dscp` or `cmake -DENABLE_SADSCP=ON`. They send a SADSCP request instead of MAP or PEER, so they cannot be combined with the MAP and PEER options:

    -J, --jitter-tolerance
    -L, --loss-tolerance
    -E, --delay-tolerance
        Tolerances to ask a DSCP value for (each defaults to 3).

    -A, --app-name
        Application name to ask a DSCP value for.

Experimental MAP and PEER options, in builds made with `./configure --enable-experimental` or `cmake -DENABLE_EXPERIMENTAL=ON`:

    -I, --metadata-id
    -V, --metadata-value
        ID and value of a METADATA option.

    --device-id
        Adds a DEVICE_ID option with the system name and machine type.

    --location
        Adds a LOCATION option.

    --user-id
        Adds a USERID option in the form user@domain.

Exit status
-----------

| Code | Meaning |
|---|---|
| 0 | The server accepted the request. |
| 1 | Nothing was sent: bad or conflicting options, or the request could not be built. |
| 2 | The wait stopped at the timeout (-T) before all servers answered. Some servers can have answered, and a mapping can exist. Use -f to stop at the first response. |
| 3 | The server refused the request with a short-lifetime error, one that may go away if the request is retried later. |
| 4 | The request failed. |

Examples
--------

  Send MAP command for TCP port 1234 bound to all internal addresses with
  lifetime set to 1 hour:

    pcpnatpmpc -i :1234 -l 3600

  Send MAP command for TCP port 1234 only to PCP server at 10.0.0.1:

    pcpnatpmpc -d -s 10.0.0.1 -i :1234

  Send PEER for 5-tuple (source: 10.0.0.2:1234, dest 8.8.8.8:9, protocol UDP):

    pcpnatpmpc -i 10.0.0.2:1234 -p 8.8.8.8:9 -u
