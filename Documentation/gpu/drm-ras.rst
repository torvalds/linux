.. SPDX-License-Identifier: GPL-2.0+

============================
DRM RAS over Generic Netlink
============================

The DRM RAS (Reliability, Availability, Serviceability) interface provides a
standardized way for GPU/accelerator drivers to expose error counters and
other reliability nodes to user space via Generic Netlink. This allows
diagnostic tools, monitoring daemons, or test infrastructure to query hardware
health in a uniform way across different DRM drivers.

Key Goals:

* Provide a standardized RAS solution for GPU and accelerator drivers, enabling
  data center monitoring and reliability operations.
* Implement a single drm-ras Generic Netlink family to meet modern Netlink YAML
  specifications and centralize all RAS-related communication in one namespace.
* Support a basic error counter interface, addressing the immediate, essential
  monitoring needs.
* Offer a flexible, future-proof interface that can be extended to support
  additional types of RAS data in the future.
* Allow multiple nodes per driver, enabling drivers to register separate
  nodes for different IP blocks, sub-blocks, or other logical subdivisions
  as applicable.

.. contents::

Nodes
=====

Nodes are logical abstractions representing an error type or error source within
the device. Each node has a type, such as error counter or retired pages.
Retired-pages nodes list the memory pages that the device has taken out of
service, with their address, size and status.

Drivers are responsible for registering and unregistering nodes via the
`drm_ras_node_register()` and `drm_ras_node_unregister()` APIs.

Node Management
-------------------

.. kernel-doc:: drivers/gpu/drm/drm_ras.c
   :doc: DRM RAS Node Management
.. kernel-doc:: drivers/gpu/drm/drm_ras.c
   :internal:

Generic Netlink Usage
=====================

The interface is implemented as a Generic Netlink family named ``drm-ras``.
User space tools can:

* List registered nodes with the ``list-nodes`` command.
* List all error counters in an node with the ``get-error-counter`` command with ``node-id``
  as a parameter.
* Query specific error counter values with the ``get-error-counter`` command, using both
  ``node-id`` and ``error-id`` as parameters.
* Clear specific error counters with the ``clear-error-counter`` command, using both
  ``node-id`` and ``error-id`` as parameters.
* Subscribe to the ``error-report`` multicast group to receive ``error-event``.
* Query specific error counter threshold with the ``get-error-threshold`` command, using both
  ``node-id`` and ``error-id`` as parameters.
* Set specific error counter threshold with the ``set-error-threshold`` command, using
  ``node-id``, ``error-id`` and ``error-threshold`` as parameters.
* List the retired pages of a node with the ``get-retired-pages`` command, using
  ``node-id`` as a parameter.
* Query the maximum number of pages a node can retire with the
  ``get-retired-pages-info`` command, using ``node-id`` as a parameter.

YAML-based Interface
--------------------

The interface is described in a YAML specification ``Documentation/netlink/specs/drm_ras.yaml``

This YAML is used to auto-generate user space bindings via
``tools/net/ynl/pyynl/ynl_gen_c.py``, and drives the structure of netlink
attributes and operations.

Usage Notes
-----------

* User space must first enumerate nodes to obtain their IDs.
* Node IDs or Node names can be used for all further queries, such as error counters.
* Error counters can be queried by either the Error ID or Error name.
* Query Parameters should be defined as part of the uAPI to ensure user interface stability.
* The interface supports future extension by adding new node types and
  additional attributes.

Example: List nodes using ynl

.. code-block:: bash

    sudo ynl --family drm_ras --dump list-nodes
    [{'device-name': '0000:03:00.0',
    'node-id': 0,
    'node-name': 'correctable-errors',
    'node-type': 'error-counter'},
    {'device-name': '0000:03:00.0',
     'node-id': 1,
     'node-name': 'uncorrectable-errors',
     'node-type': 'error-counter'}]

Example: List all error counters using ynl

.. code-block:: bash

    sudo ynl --family drm_ras --dump get-error-counter --json '{"node-id":0}'
    [{'error-id': 1, 'error-name': 'error_name1', 'error-value': 0},
    {'error-id': 2, 'error-name': 'error_name2', 'error-value': 0}]

Example: Query an error counter for a given node

.. code-block:: bash

    sudo ynl --family drm_ras --do get-error-counter --json '{"node-id":0, "error-id":1}'
    {'error-id': 1, 'error-name': 'error_name1', 'error-value': 0}

Example: Clear an error counter for a given node

.. code-block:: bash

    sudo ynl --family drm_ras --do clear-error-counter --json '{"node-id":0, "error-id":1}'
    None

Example: Subscribe to ``error-report`` multicast group

.. code-block:: bash

    sudo ynl --family drm_ras --output-json --subscribe error-report

.. code-block:: json

    {
        "name": "error-event",
        "msg": {
            "device-name": "0000:03:00.0",
            "node-id": 1,
            "node-name": "uncorrectable-errors",
            "error-id": 1,
            "error-name": "error_name1",
            "error-value": 1
        }
    }

Example: Query error threshold of a given counter

.. code-block:: bash

    sudo ynl --family drm_ras --do get-error-threshold --json '{"node-id":0, "error-id":1}'
    {'error-id': 1, 'error-name': 'error_name1', 'error-threshold': 16}

Example: Set error threshold of a given counter

.. code-block:: bash

    sudo ynl --family drm_ras --do set-error-threshold --json '{"node-id":0, "error-id":1, "error-threshold":8}'
    None

Example: List the retired pages of a given node

.. code-block:: bash

    sudo ynl --family drm_ras --dump get-retired-pages --json '{"node-id":2}'
    [{'address': 12806983680, 'size': 4096, 'status': 'retired'},
     {'address': 12806987776, 'size': 4096, 'status': 'retired'}]

Example: Query the maximum number of retired pages of a given node

.. code-block:: bash

    sudo ynl --family drm_ras --do get-retired-pages-info --json '{"node-id":2}'
    {'max-pages': 64}
