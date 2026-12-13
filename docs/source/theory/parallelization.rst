.. _theory_parallelization:

===============
Parallelization
===============

OpenSD distributes flow circuits and heat slabs among MPI processes (ranks).
Within each rank, OpenMP threads can evaluate independent face momentum
equations and update owned nodes and faces. The pressure correction couples
the nodes of a circuit, so all ranks assigned to that circuit participate in
the linear solve. For run-time settings, see :ref:`usersguide_parallel`.

Domain Decomposition
====================

OpenSD distributes work in two stages.

#. **Allocate ranks to components.** Each fluid node contributes one unit of
   work. Each solid node contributes one unit by default, adjustable through
   :envvar:`OPENSD_SOLID_NODE_WEIGHT`. Larger circuits can receive several
   ranks, and smaller components can share a rank. Each heat slab stays on
   one rank so that its energy balance includes all axial conduction terms.
   OpenSD redistributes any excess slab ranks to the flow circuits, assigning
   each available rank to the circuit with the most work per assigned rank.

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
``VecGhostUpdateBegin`` and ``VecGhostUpdateEnd``. Fluid–solid coupling and
convergence checks span the model because a slab and its adjoining fluid
faces can belong to different circuit communicators.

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

For each slab, the fluid face owners supply static temperature, velocity,
density, specific heat and thermal conductivity to the slab owner through
``MPI_Reduce``. Only the owner of each face contributes to its entry in the
sum. The slab owner uses these values to evaluate the pipe heat-transfer
coefficients and solve the solid energy balance :eq:`solid_discrete`.

In a **multi-rank transient** calculation, the following sequence allows
the fluid and solid solves to overlap.

#. **Predict.** While slab owners solve for solid temperatures, fluid ranks
   solve for enthalpy using the previous interface heat rates.
#. **Exchange.** Each slab owner broadcasts the new solid temperatures,
   heat-transfer coefficients and wall heat rates with ``MPI_Bcast``.
   Each rank rebuilds the heat inputs for its fluid faces.
#. **Correct.** Fluid ranks solve the enthalpy equation again with the
   updated heat rates. Setting :envvar:`OPENSD_LAGGED_COUPLING` skips this
   second solve. The new heat rates then enter the next fluid iteration.

For **steady-state or single-rank** calculations, the solver updates the
solid temperatures and wall heat rates before a single fluid energy solve.
In either sequence, the fluid energy solve uses PETSc to assemble and solve
the circuit system and refresh ghost enthalpies.

Coupled convergence
-------------------

After the fluid energy solve, face owners return updated static temperatures
to the slab owners for the residual calculation. A model-wide
``MPI_Allreduce`` computes a separate maximum for mass, momentum, fluid energy
and solid energy. All four maxima must fall below their respective tolerances.
Otherwise, all ranks return to the :ref:`flow iteration <alg-transient-parallel>`
with the updated thermal state. On convergence, the solver accepts the
current state and advances to the next time step in a transient calculation.

.. bibliography::
   :style: unsrt
   :filter: docname in docnames
