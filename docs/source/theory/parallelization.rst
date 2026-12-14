.. _theory_parallelization:

===============
Parallelization
===============

OpenSD distributes fluid-only models across MPI ranks. If the geometry
contains any HSLAB, rank 0 runs the complete model, including all circuits.
Other ranks stop after reading the geometry and wait for finalization.

Within each rank, OpenMP threads can evaluate independent face momentum
equations and update owned nodes and faces. The pressure correction couples
the nodes of a circuit, so all ranks assigned to that circuit participate in
the linear solve. For run-time settings, see :ref:`usersguide_parallel`.

Domain Decomposition
====================

For fluid-only models, OpenSD distributes work in two stages.

#. **Allocate ranks to circuits.** OpenSD estimates the work of each circuit
   from its fluid node count. Large circuits can span multiple ranks and
   small circuits can share a rank.

#. **Partition each flow circuit.** OpenSD creates a communicator for each
   circuit with ``MPI_Comm_split``. A single-rank circuit remains intact.
   For a circuit spanning several ranks, METIS :cite:`metis2013` partitions
   the graph of nodes and connecting faces to balance the work and limit
   the number of connections crossing partition boundaries.

Each node has one owner. A face belongs to the rank that owns its upstream
node in the circuit connectivity. A **ghost** is a local copy of a node or
face owned by another rank and needed for a local calculation.

For example, suppose a face connects an upstream node on rank A to a
downstream node on rank B. Rank A computes the face flow rate. Rank B
needs that rate for the downstream mass balance, so it keeps a ghost copy
of the face. In turn, rank A needs the downstream pressure correction to
correct the face flow rate. These two dependencies determine the order of
the exchanges below.

.. _data-communication-computation:

Data Communication and Computation
==================================

PETSc exchanges data between owners and ghosts within a circuit through
``VecGhostUpdateBegin`` and ``VecGhostUpdateEnd``. Convergence checks
combine residuals across the active ranks.

.. _alg-transient-parallel:

Flow iteration
--------------

At the start of a time step, the solver uses estimates of enthalpy,
pressure and density. Each coupled iteration first brings the mass and
momentum equations to convergence.

#. **Predict face flow rates.** Each rank solves the momentum equations for
   its owned faces and exchanges the preliminary flow rates and linearized
   coefficients with ranks that hold ghost copies of those faces.

#. **Solve for pressure corrections.** Each rank assembles the rows of
   :math:`A p'_0 = b` for its owned nodes using contributions from all
   incident faces. PETSc solves the distributed system with ``KSPSolve``.
   The ranks then exchange the nodal corrections :math:`p'_0`.

#. **Correct the flow field.** Face owners correct the flow rates and
   refresh ghost faces. Node owners update pressure, velocity and density.
   Each rank uses the exchanged velocity and pressure correction to update
   its ghost nodes and recomputes their density from the equation of state.
   Face owners then update face properties and exchange face densities.

#. **Test flow convergence.** Each rank evaluates mass and momentum
   residuals on its owned entities. An ``MPI_Allreduce`` takes the maximum
   of each residual across all ranks. If either maximum exceeds or equals
   the flow tolerance, all ranks repeat the flow iteration.

When the temperature solve is disabled, flow convergence completes the
iteration. Otherwise, the solver proceeds to the energy equations.

Fluid–solid energy coupling
---------------------------

Rank 0 solves the heat slabs in input order. It evaluates each wall's
heat transfer using local fluid properties, solves the solid energy balance
:eq:`solid_discrete` and applies the wall heat rates directly to the adjacent
fluid faces. The fluid energy solve then uses these heat rates. No slab
temperatures or boundary data are exchanged between MPI ranks.

.. bibliography::
   :style: unsrt
   :filter: docname in docnames
