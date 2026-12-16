# Copyright (C) 2021 ASTRON (Netherlands Institute for Radio Astronomy)
# SPDX-License-Identifier: GPL-3.0-or-later

import everybeam as eb
import numpy as np
import idg
import idg.calibration
from idg.h5parmwriter import H5ParmWriter
from idg.basisfunctions import LagrangePolynomial
from idg.idgcaldpstepbase import IDGCalDPStepBase
from idg.idgcalutils import (
    apply_beam,
    expand_basis_functions,
    next_composite,
    idgwindow,
    get_aterm_offsets,
    init_h5parm_solution_table,
)
import astropy.io.fits as fits
import scipy.linalg
import time
import logging

class IDGCalDPStepRapthorDirac(IDGCalDPStepBase):
    def update_info(self, dpinfo):
        super().update_info(dpinfo)
        self.ms_name = dpinfo.ms_name
        if self.usebeammodel:
            self.telescope = eb.load_telescope(
                self.ms_name, beam_normalisation_mode=self.beamnormalisationmode
            )
        if self.antenna_constraint:
            self.antenna_constraint = [
                [self.info.antenna_names.index(antenna) for antenna in antenna_group]
                for antenna_group in self.antenna_constraint
            ]
            self.A_antenna_constraint = np.eye(self.info.n_antenna)
            for antenna_group in self.antenna_constraint:
                self.A_antenna_constraint[
                    np.ix_(antenna_group, antenna_group)
                ] = 1.0 / len(antenna_group)
        else:
            self.A_antenna_constraint = np.zeros((0,0))

        sidereal_day = 86164.0905;
        angular_speed = 2 * np.pi * dpinfo.time_interval / sidereal_day;
        dec = dpinfo.phase_center[1]
        self.scaled_ncp = angular_speed*np.array((0.0, np.cos(dec), np.sin(dec)), dtype=np.float32)
        self.channel_width = dpinfo.channel_widths[0]

    def read_parset(self, parset, prefix):
        """
        Read relevant information from a given parset

        Parameters
        ----------
        parset : dp3.ParameterSet
            ParameterSet object provided by DP3
        prefix : str
            Prefix to be used when reading the parset.
        """

        self.proxytype = parset.get_string(prefix + "proxytype", "CPU")

        self.write_model_data = parset.get_bool(prefix + "writemodeldata", False)
        self.usebeammodel = parset.get_bool(prefix + "usebeammodel", False)
        self.cache_phasors = parset.get_bool(prefix + "cachephasors", True)
        self.beammode = parset.get_string(prefix + "beammode", "default")
        self.beamnormalisationmode = eb.parse_beam_normalisation_mode(
            parset.get_string(prefix + "beamnormalisationmode", "full")
        )

        solint = parset.get_int(prefix + "solint", 0)
        if solint:
            self.ampl_interval = solint
            self.phase_interval = solint
        else:

            self.ampl_interval = parset.get_int(prefix + "solintamplitude", 0)
            self.phase_interval = parset.get_int(prefix + "solintphase", 0)

        # solintamplitude should be divisible by solintphase, check and correct if that's not the case
        remainder = self.ampl_interval % self.phase_interval
        if remainder != 0:
            logging.warning(
                f"Specified amplitude solution interval {self.ampl_interval} is not an integer multiple of the phase solution interval {self.phase_interval}. Amplitude soluton interval will be modified to {self.ampl_interval + remainder}"
            )
            self.ampl_interval += remainder

        self.imagename = parset.get_string(prefix + "modelimage")
        self.padding = parset.get_float(prefix + "padding", 1.2)
        self.nr_correlations = parset.get_int(prefix + "nrcorrelations", 4)
        self.subgrid_size = parset.get_int(prefix + "subgridsize", 32)

        self.taper_support = parset.get_int(prefix + "tapersupport", 7)
        wterm_support = parset.get_int(prefix + "wtermsupport", 5)
        aterm_support = parset.get_int(prefix + "atermsupport", 5)
        self.kernel_size = self.taper_support + wterm_support + aterm_support

        # get polynomial degrees for amplitude/phase
        ampl_order = parset.get_int(prefix + "polynomialdegamplitude", 2)
        phase_order = parset.get_int(prefix + "polynomialdegphase", 1)

        # Solver related
        # Factor between 0 and 1 with which to update solution between iterations
        self.solver_update_gain = parset.get_float(prefix + "solverupdategain", 0.5)
        # Tolerance pseudo inverse
        self.pinv_tol = parset.get_double(prefix + "tolerancepinv", 1e-9)
        # Maximum number of iterations
        self.max_iter = parset.get_int(prefix + "maxiter", 1)
        # LBFGS solver parameters
        # History size
        self.lbfgs_history=parset.get_int(prefix+"lbfgshistory",10)
        # Minibatches (=1 means full batch solving, otherwise channels will be
        # divided into this many minibatches)
        self.lbfgs_minibatches=parset.get_int(prefix+"lbfgsminibatches",1)
        # Epochs (number of times full data is passed through)
        # Total iterations: minibatches x epochs x max_iter
        self.lbfgs_epochs=parset.get_int(prefix+"lbfgsepochs",1)
        # Initial timestep max iterations
        self.lbfgs_init_maxiter=parset.get_int(prefix+"initial_maxiter",40)

        # H5Parm output file related
        self.h5parm_fname = parset.get_string(prefix + "h5parm", "idgcal.h5")
        self.h5parm_solsetname = parset.get_string(
            prefix + "h5parmsolset", "coefficients000"
        )
        self.h5parm_overwrite = parset.get_bool(prefix + "h5parmoverwrite", True)

        self.w_step = parset.get_float(prefix + "wstep", 400.0)

        self.nr_channels_per_block = parset.get_int(prefix + "nr_channels_per_block", 0)
        self.apply_phase_constraint = parset.get_bool(
            prefix + "apply_phase_constraint", False
        )

        if prefix + "antennaconstraint" in parset:
            self.antenna_constraint = [
                [str(antenna) for antenna in constraint]
                for constraint in parset[prefix + "antennaconstraint"]
            ]
        else:
            self.antenna_constraint = None

        self.shift = np.array((0.0, 0.0), dtype=np.float32)

        # Number of phase updates per amplitude interval
        self.nr_phase_updates = self.ampl_interval // self.phase_interval

        # Initialize amplitude and phase polynomial
        self.ampl_poly = LagrangePolynomial(order=ampl_order)
        self.phase_poly = LagrangePolynomial(order=phase_order)

        self.nr_parameters0 = 4 * self.ampl_poly.nr_coeffs + self.phase_poly.nr_coeffs
        self.nr_parameters = (
            4 * self.ampl_poly.nr_coeffs
            + self.phase_poly.nr_coeffs * self.nr_phase_updates
        )

    def initialize(self):
        self.is_initialized = True

        # Counter for the number of calls to process_buffers
        self.count_process_buffer_calls = 0

        # Extract the time info and cast into a time array
        tstart = self.info.start_time
        # Time array should match "amplitude time blocks"
        nsteps = (self.info.n_times // self.ampl_interval) * self.ampl_interval
        dt = self.info.time_interval
        time_array = np.linspace(
            tstart, tstart + dt * nsteps, num=nsteps, endpoint=False
        )
        # Get time centroids per amplitude/phase solution interval
        self.time_array_ampl = (
            time_array[:: self.ampl_interval] + (self.ampl_interval - 1) * dt / 2.0
        )
        self.time_array_phase = (
            time_array[:: self.phase_interval] + (self.phase_interval - 1) * dt / 2.0
        )

        self.nr_stations = self.info.n_antenna
        self.nr_baselines = (self.nr_stations * (self.nr_stations - 1)) // 2
        self.frequencies = np.array(self.info.channel_frequencies, dtype=np.float32)
        self.nr_channels = len(self.frequencies)

        # while initializing, we keep nr_channel_blocks==1
        if self.nr_channels_per_block == 0:
            self.nr_given_channel_blocks = 1
            self.nr_channels_per_block = self.nr_channels
        else: # nr_channels_per_block>0 and is explicitly given in parset
            self.nr_given_channel_blocks = self.nr_channels // self.nr_channels_per_block
            self.nr_channels_per_block = self.nr_channels

        self.nr_channel_blocks = self.nr_channels // self.nr_channels_per_block
        assert self.nr_channel_blocks * self.nr_channels_per_block == self.nr_channels
        assert self.nr_given_channel_blocks >= self.nr_channel_blocks

        self.frequencies = self.frequencies.reshape(
            (self.nr_channel_blocks, self.nr_channels_per_block)
        )
        self.freq_array = np.mean(self.frequencies, axis=-1)

        self.baselines = np.zeros(shape=(self.nr_baselines, 2), dtype=np.int32)

        station1 = np.array(self.info.first_antenna_indices)
        station2 = np.array(self.info.second_antenna_indices)
        self.auto_corr_mask = station1 != station2
        self.baselines[:, 0] = station1[self.auto_corr_mask]
        self.baselines[:, 1] = station2[self.auto_corr_mask]

        # Axes data
        axes_labels = ["freq", "ant", "time", "dir"]
        axes_data_amplitude = dict(
            zip(
                axes_labels,
                (
                    self.nr_given_channel_blocks,
                    self.nr_stations,
                    self.time_array_ampl.size,
                    self.ampl_poly.nr_coeffs,
                ),
            )
        )
        axes_data_phase = dict(
            zip(
                axes_labels,
                (
                    self.nr_given_channel_blocks,
                    self.nr_stations,
                    self.time_array_phase.size,
                    self.phase_poly.nr_coeffs,
                ),
            )
        )

        # Initialize h5parm file
        self.h5writer = H5ParmWriter(
            self.h5parm_fname,
            solution_set_name=self.h5parm_solsetname,
            overwrite=self.h5parm_overwrite,
        )

        # Add antenna/station info
        self.h5writer.add_antennas(self.info.antenna_names, self.info.antenna_positions)

        if self.proxytype.lower() == "gpu":
            self.proxy = idg.HybridCUDA.GenericOptimized()
        else:
            self.proxy = idg.CPU.Optimized()

        # read image dimensions from fits header
        h = fits.getheader(self.imagename)
        N0 = h["NAXIS1"]
        self.cell_size = np.deg2rad(abs(h["CDELT1"]))

        # Pointing of image
        # TODO This should be checked against the pointing in the MS
        self.ra = np.deg2rad(h["CRVAL1"])
        self.dec = np.deg2rad(h["CRVAL2"])

        # compute padded image size
        N = next_composite(int(N0 * self.padding))
        self.grid_size = N
        self.image_size = N * self.cell_size

        # Initialize solution tables for amplitude and phase coefficients
        # TODO: maybe pass parset as string to HISTORY?
        init_h5parm_solution_table(
            self.h5writer,
            "amplitude1",
            axes_data_amplitude,
            self.info.antenna_names,
            self.time_array_ampl,
            self.freq_array,
            self.image_size,
            self.subgrid_size,
        )
        init_h5parm_solution_table(
            self.h5writer,
            "amplitude2",
            axes_data_amplitude,
            self.info.antenna_names,
            self.time_array_ampl,
            self.freq_array,
            self.image_size,
            self.subgrid_size,
        )
        init_h5parm_solution_table(
            self.h5writer,
            "slowphase1",
            axes_data_amplitude,
            self.info.antenna_names,
            self.time_array_ampl,
            self.freq_array,
            self.image_size,
            self.subgrid_size,
        )
        init_h5parm_solution_table(
            self.h5writer,
            "slowphase2",
            axes_data_amplitude,
            self.info.antenna_names,
            self.time_array_ampl,
            self.freq_array,
            self.image_size,
            self.subgrid_size,
        )
        init_h5parm_solution_table(
            self.h5writer,
            "phase",
            axes_data_phase,
            self.info.antenna_names,
            self.time_array_phase,
            self.freq_array,
            self.image_size,
            self.subgrid_size,
        )

        # Initialize empty grid
        self.grid = np.zeros(
            shape=(self.nr_correlations, self.grid_size, self.grid_size),
            dtype=idg.gridtype,
        )

        # Initialize taper
        taper = idgwindow(self.subgrid_size, self.taper_support, self.padding)
        self.taper2 = np.outer(taper, taper).astype(np.float32)

        taper_ = np.fft.fftshift(np.fft.fft(np.fft.ifftshift(taper)))
        taper_grid = np.zeros(self.grid_size, dtype=np.complex128)
        taper_grid[
            (self.grid_size - self.subgrid_size)
            // 2 : (self.grid_size + self.subgrid_size)
            // 2
        ] = taper_ * np.exp(
            -1j * np.linspace(-np.pi / 2, np.pi / 2, self.subgrid_size, endpoint=False)
        )
        taper_grid = (
            np.fft.fftshift(np.fft.ifft(np.fft.ifftshift(taper_grid))).real
            * self.grid_size
            / self.subgrid_size
        )
        taper_grid0 = taper_grid[(N - N0) // 2 : (N + N0) // 2]

        # read image data, assume Stokes I
        d = fits.getdata(self.imagename)
        # set all NaN to zero
        d[np.isnan(d)]=0

        self.grid[0, (N - N0) // 2 : (N + N0) // 2, (N - N0) // 2 : (N + N0) // 2] = d[
            0, 0, :, :
        ] / np.outer(taper_grid0, taper_grid0)
        self.grid[3, (N - N0) // 2 : (N + N0) // 2, (N - N0) // 2 : (N + N0) // 2] = d[
            0, 0, :, :
        ] / np.outer(taper_grid0, taper_grid0)

        self.proxy.set_grid(self.grid)
        self.proxy.transform(idg.ImageDomainToFourierDomain)

        self.proxy.init_cache(
            self.subgrid_size, self.cell_size, self.w_step, self.shift
        )

        self.aterm_offsets = get_aterm_offsets(
            self.nr_phase_updates, self.ampl_interval
        )

        self.Bampl1, self.Tampl = expand_basis_functions(
            self.ampl_poly, self.subgrid_size, self.image_size, 1.0, 0.0
        )
        self.Bampl2, self.Tampl = expand_basis_functions(
            self.ampl_poly, self.subgrid_size, self.image_size, 0.0, 1.0
        )
        self.Bslowphase1, self.Tampl = expand_basis_functions(
            self.ampl_poly, self.subgrid_size, self.image_size, 1.0, 0.0
        )
        self.Bslowphase2, self.Tampl = expand_basis_functions(
            self.ampl_poly, self.subgrid_size, self.image_size, 0.0, 1.0
        )
        self.Bphase, self.Tphase = expand_basis_functions(
            self.phase_poly, self.subgrid_size, self.image_size
        )

        gs = eb.GridSettings()
        gs.width = gs.height = self.subgrid_size
        gs.ra = self.ra
        gs.dec = self.dec
        gs.dl = -self.image_size / self.subgrid_size
        gs.dm = -self.image_size / self.subgrid_size
        gs.l_shift = -0.5 * gs.dl
        gs.m_shift = 0.5 * gs.dm
        self.gs = gs

        # remember previous solution
        self.initial_parameters=np.zeros(0)

    def process_buffers(self):
        """
        Processing the buffers. This is the central method within any class that
        derives from dp3.Step
        """

        if not self.is_initialized:
            self.initialize()

        # Concatenate accumulated data and display just the shapes
        visibilities = self._extract_buffer("visibilities")
        flags = self._extract_buffer("flags")
        weights = self._extract_buffer("weights")
        uvw_ = self._extract_buffer("uvw", apply_autocorr_mask=False)
        uvw = np.zeros(
            shape=(self.nr_baselines, self.ampl_interval, 3), dtype=np.float32
        )

        uvw[..., 0] = uvw_[self.auto_corr_mask, :, 0]
        uvw[..., 1] = -uvw_[self.auto_corr_mask, :, 1]
        uvw[..., 2] = -uvw_[self.auto_corr_mask, :, 2]

        times = np.array([dpbuffer.get_time() for dpbuffer in self.dpbuffers])

        # Flag NaNs
        flags[np.isnan(visibilities)] = True

        # Set weights of flagged visibilities to zero
        weights *= ~flags

        # Even with weight=0, NaNs still propagate, so set NaN visiblities to zero
        visibilities[np.isnan(visibilities)] = 0.0

        if self.usebeammodel:
            # TODO Pass self.beammode here once the gridded_response function
            # from the EveryBeam python interface supports that
            aterms_beam = self.telescope.gridded_response(
                self.gs, np.mean(times), np.mean(self.frequencies)
            )
        else:
            aterms_beam = None

        self.proxy.calibrate_init(
            self.kernel_size,
            self.frequencies,
            visibilities,
            weights,
            uvw,
            self.baselines,
            self.aterm_offsets,
            aterms_beam,
            self.taper2,
            self.scaled_ncp,
            self.channel_width,
            self.cache_phasors
        )

        # Initialize coefficients, both for amplitude and phase
        # The amplitude coefficients are initialized with ones for the constant in the polynomial expansion (X0)
        # and zeros otherwise (X1). The parameters for the phases are initialized with zeros (X2).
        X0 = np.ones((self.nr_given_channel_blocks, self.nr_stations, 1))
        X1 = np.zeros(
            (self.nr_given_channel_blocks, self.nr_stations, self.ampl_poly.nr_coeffs - 1)
        )
        X2 = np.zeros(
            (
                self.nr_given_channel_blocks,
                self.nr_stations,
                self.nr_parameters - 4 * self.ampl_poly.nr_coeffs,
            )
        )

        parameters = np.concatenate(
            (X0, X1, X0, X1, 0 * X0, X1, 0 * X0, X1, X2), axis=-1
        )
        # Map parameters to orthonormal basis
        parameters = transform_parameters(
            np.linalg.inv(self.Tampl),
            np.linalg.inv(self.Tphase),
            parameters,
            self.ampl_poly.nr_coeffs,
            self.phase_poly.nr_coeffs,
            self.nr_stations,
            self.nr_phase_updates,
        )

        converged = False
        timer = -time.time()
        timer0 = 0
        timer1 = 0

        # make bases suitable for C++ side
        amp_basis1=np.ascontiguousarray(self.Bampl1,dtype=np.float64)
        amp_basis2=np.ascontiguousarray(self.Bampl2,dtype=np.float64)
        slow_phase_basis1=np.ascontiguousarray(self.Bslowphase1,dtype=np.float64)
        slow_phase_basis2=np.ascontiguousarray(self.Bslowphase2,dtype=np.float64)
        phase_basis=np.ascontiguousarray(self.Bphase,dtype=np.float64)
        # antenna_constraint is a projection matrix that enforces groups of antennas
        # to have the same solutions. It is applied to the parameters when evaluating
        # the cost function and it's derivatives
        antenna_constraint=np.ascontiguousarray(self.A_antenna_constraint,dtype=np.float64)
 
        timer0 -= time.time()
                
        x_low = np.ones(parameters.shape)*(-1000.0)
        x_high = np.ones(parameters.shape)*(1000.0)

        lbfgs_max_iter=self.max_iter
        lbfgs_history_size=self.lbfgs_history
        lbfgs_minibatch_size=self.lbfgs_minibatches # at each iteration, divide channels to this many mini batches
        lbfgs_epochs=self.lbfgs_epochs # in one epoch, pass through all mini batches

        if self.initial_parameters.size > 0:
            parameters=self.initial_parameters.copy()
            # use full batch or minibatch mode
            residual=idg.calibration.lbfgs_fit_rapthor(self.proxy,
               parameters,
               x_low, x_high, amp_basis1, amp_basis2, slow_phase_basis1, slow_phase_basis2, phase_basis,
               antenna_constraint, lbfgs_max_iter, lbfgs_history_size, lbfgs_minibatch_size, lbfgs_epochs, self.nr_channels
            )
        else:
            # start of the data
            # use full batch mode
            residual=idg.calibration.lbfgs_fit_rapthor(self.proxy,
               parameters,
               x_low, x_high, amp_basis1, amp_basis2, slow_phase_basis1, slow_phase_basis2, phase_basis,
               antenna_constraint, min(self.lbfgs_init_maxiter,lbfgs_max_iter*lbfgs_epochs*lbfgs_minibatch_size), lbfgs_history_size, 1, 1, self.nr_channels
            )

        logging.debug(f'residual {residual}')

        self.initial_parameters=parameters.copy()

        timer0 += time.time()

        parameters_polynomial = parameters.copy()

        # Map parameters back to original basis
        parameters_polynomial = transform_parameters(
            self.Tampl,
            self.Tphase,
            parameters_polynomial,
            self.ampl_poly.nr_coeffs,
            self.phase_poly.nr_coeffs,
            self.nr_stations,
            self.nr_phase_updates,
        )

        # Reshape amplitude and slow phase parameters coefficient to match desired shape
        # amplitude parameters: reshaped into (nr_stations, 1, nr_parameters_ampl) array
        amplitude_shape = (self.nr_given_channel_blocks, self.nr_stations, 1, self.ampl_poly.nr_coeffs)
        amplitude1_coefficients = parameters_polynomial[
            :, :, : self.ampl_poly.nr_coeffs
        ].reshape(*amplitude_shape)
        amplitude2_coefficients = parameters_polynomial[
            :, :, self.ampl_poly.nr_coeffs : 2 * self.ampl_poly.nr_coeffs
        ].reshape(*amplitude_shape)
        slowphase1_coefficients = parameters_polynomial[
            :, :, 2 * self.ampl_poly.nr_coeffs : 3 * self.ampl_poly.nr_coeffs
        ].reshape(*amplitude_shape)
        slowphase2_coefficients = parameters_polynomial[
            :, :, 3 * self.ampl_poly.nr_coeffs : 4 * self.ampl_poly.nr_coeffs
        ].reshape(*amplitude_shape)
        # phase parameters: reshaped into (nr_stations, nr_phase_updates, nr_parameters_phase) array
        phase_coefficients = parameters_polynomial[
            :, :, 4 * self.ampl_poly.nr_coeffs : :
        ].reshape(
            self.nr_given_channel_blocks,
            self.nr_stations,
            self.nr_phase_updates,
            self.phase_poly.nr_coeffs,
        )

        offset_amplitude = (0, 0, self.count_process_buffer_calls, 0)
        offset_phase = (
            0,
            0,
            self.count_process_buffer_calls * self.nr_phase_updates,
            0,
        )
        self.h5writer.fill_solution_table(
            "amplitude1_coefficients", amplitude1_coefficients, offset_amplitude
        )
        self.h5writer.fill_solution_table(
            "amplitude2_coefficients", amplitude2_coefficients, offset_amplitude
        )
        self.h5writer.fill_solution_table(
            "slowphase1_coefficients", slowphase1_coefficients, offset_amplitude
        )
        self.h5writer.fill_solution_table(
            "slowphase2_coefficients", slowphase2_coefficients, offset_amplitude
        )
        self.h5writer.fill_solution_table(
            "phase_coefficients", phase_coefficients, offset_phase
        )

        self.count_process_buffer_calls += 1

def transform_parameters(
    tmat_amplitude,
    tmat_phase,
    parameters,
    nr_amplitude_params,
    nr_phase_params,
    nr_stations,
    nr_timeslots,
):
    """
    Transform parameters (between orthonormalized and regular basis)

    Parameters
    ----------
    tmat_amplitude : np.ndarray
        Transformation matrix for the amplitudes
    tmat_phase: np.ndarray
        Transformation matrix for the phases
    parameters : np.ndarray
        Matrix with parameters
    nr_amplitude_params : int
        Number of amplitude parameters
    nr_phase_params : int
        Number of phase parameters
    nr_stations : int
        Number of stations
    nr_timeslots : int
        Number of timeslots
    """

    # Map the amplitudes
    for j in range(4):
        parameters[:, :, j * nr_amplitude_params : (j + 1) * nr_amplitude_params] = (
            parameters[:, :, j * nr_amplitude_params : (j + 1) * nr_amplitude_params]
            @ tmat_amplitude.T
        )

    # Map the phases
    for j in range(nr_timeslots):
        slicer = slice(
            4 * nr_amplitude_params + j * nr_phase_params,
            4 * nr_amplitude_params + (j + 1) * nr_phase_params,
        )
        parameters[:, :, slicer] = parameters[:, :, slicer] @ tmat_phase.T
    return parameters
