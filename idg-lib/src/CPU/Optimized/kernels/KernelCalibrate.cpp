// Copyright (C) 2020 ASTRON (Netherlands Institute for Radio Astronomy)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <xtensor/xtensor.hpp>

#include "common/memory.h"
#include "common/Types.h"
#include "common/Index.h"

#include "Math.h"

#if not defined(__PPC__)
inline size_t index_phasors(unsigned int nr_channels, unsigned int subgrid_size,
                            unsigned int time, unsigned int chan,
                            unsigned int pixel) {
  // phasor: [nr_baselines*nr_times][nr_channels][nr_pixels]
  return static_cast<size_t>(time) * nr_channels * subgrid_size * subgrid_size +
         static_cast<size_t>(chan) * subgrid_size * subgrid_size +
         static_cast<size_t>(pixel);
}

namespace idg {
namespace kernel {
namespace cpu {
namespace optimized {

void kernel_calibrate(
    const unsigned int nr_subgrids, const unsigned int nr_polarizations,
    const unsigned long grid_size, const unsigned int subgrid_size,
    const float image_size, const float w_step_in_lambda,
    const float* __restrict__ shift, const unsigned int nr_channels,
    const unsigned int nr_stations, const unsigned int nr_terms,
    const unsigned int nr_time_slots, const idg::UVW<float>* uvw,
    const float* wavenumbers, std::complex<float>* visibilities,
    const float* weights, const std::complex<float>* aterms,
    const std::complex<float>* aterm_derivatives,
    const unsigned int* aterm_indices, const idg::Metadata* metadata,
    const std::complex<float>* subgrid, const std::complex<float>* phasors,
    double* hessian, double* gradient, double* residual) {
#if defined(USE_LOOKUP)
  initialize_lookup();
#endif

  // Initialize local residual
  auto residual_local = xt::xtensor<double, 1>::from_shape({nr_subgrids});
  residual_local.fill(0.0);

  // Initialize local gradient
  auto gradient_local = xt::xtensor<double, 3>::from_shape(
      {nr_subgrids, nr_time_slots, nr_terms});
  gradient_local.fill(0.0);

  // Initialize local hessian
  xt::xtensor<double, 4> hessian_local;
  if (hessian) {
    hessian_local = xt::xtensor<double, 4>::from_shape(
        {nr_subgrids, nr_time_slots, nr_terms, nr_terms});
    hessian_local.fill(0.0);
  }

// Iterate all subgrids
#pragma omp parallel for schedule(guided)
  for (unsigned int s = 0; s < nr_subgrids; s++) {
    // Load metadata
    const idg::Metadata m = metadata[s];
    const unsigned int time_offset = m.time_index;
    const unsigned int nr_timesteps = m.nr_timesteps;
    const unsigned int channel_begin = m.channel_begin;
    const unsigned int channel_end = m.channel_end;
    const unsigned int station1 = m.baseline.station1;
    const unsigned int station2 = m.baseline.station2;

    // Initialize aterm index to first timestep
    unsigned int aterm_idx_previous = aterm_indices[time_offset];

    // Storage
    unsigned nr_pixels = subgrid_size * subgrid_size;

    float* pixels_xx_real = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_xy_real = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_yx_real = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_yy_real = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_xx_imag = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_xy_imag = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_yx_imag = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));
    float* pixels_yy_imag = static_cast<float*>(std::aligned_alloc(
        ALIGNMENT, nr_pixels * (nr_terms + 1) * sizeof(float)));

    assert(pixels_xx_real);
    assert(pixels_xy_real);
    assert(pixels_yx_real);
    assert(pixels_yy_real);
    assert(pixels_xx_imag);
    assert(pixels_xy_imag);
    assert(pixels_yx_imag);
    assert(pixels_yy_imag);

    // Iterate all timesteps
    for (unsigned int time = 0; time < nr_timesteps; time++) {
      int time_idx = time_offset + time;

      // Get aterm indices for current timestep
      const unsigned int aterm_idx_current = aterm_indices[time_offset + time];

      // Determine whether aterm has changed
      bool aterm_changed = aterm_idx_previous != aterm_idx_current;

      if (time == 0 || aterm_changed) {
        // Apply aterm to subgrid
        for (unsigned term_nr = 0; term_nr < (nr_terms + 1); term_nr++) {
          for (unsigned i = 0; i < nr_pixels; i++) {
            int y = i / subgrid_size;
            int x = i % subgrid_size;

            // Compute shifted position in subgrid
            int x_src = (x + (subgrid_size / 2)) % subgrid_size;
            int y_src = (y + (subgrid_size / 2)) % subgrid_size;

            // Load pixel values
            std::complex<float> pixels[nr_polarizations];
            for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
              size_t src_idx = index_subgrid(nr_polarizations, subgrid_size, s,
                                             pol, y_src, x_src);
              pixels[pol] = subgrid[src_idx];
            }

            // Get pointer to first aterm
            std::complex<float>* aterm1_ptr;

            if (term_nr == nr_terms) {
              unsigned int station1_idx =
                  index_aterm(subgrid_size, nr_polarizations, nr_stations,
                              aterm_idx_current, station1, y, x, 0);
              aterm1_ptr = (std::complex<float>*)&aterms[station1_idx];
            } else {
              unsigned int station1_idx =
                  index_aterm(subgrid_size, nr_polarizations, nr_terms,
                              aterm_idx_current, term_nr, y, x, 0);
              aterm1_ptr =
                  (std::complex<float>*)&aterm_derivatives[station1_idx];
            }

            // Get pointer to second aterm
            unsigned int station2_idx =
                index_aterm(subgrid_size, nr_polarizations, nr_stations,
                            aterm_idx_current, station2, y, x, 0);
            std::complex<float>* aterm2_ptr =
                (std::complex<float>*)&aterms[station2_idx];

            // Apply aterm
            apply_aterm_degridder(pixels, aterm1_ptr, aterm2_ptr);

            // Store pixels
            pixels_xx_real[term_nr * nr_pixels + i] = pixels[0].real();
            pixels_xy_real[term_nr * nr_pixels + i] = pixels[1].real();
            pixels_yx_real[term_nr * nr_pixels + i] = pixels[2].real();
            pixels_yy_real[term_nr * nr_pixels + i] = pixels[3].real();
            pixels_xx_imag[term_nr * nr_pixels + i] = pixels[0].imag();
            pixels_xy_imag[term_nr * nr_pixels + i] = pixels[1].imag();
            pixels_yx_imag[term_nr * nr_pixels + i] = pixels[2].imag();
            pixels_yy_imag[term_nr * nr_pixels + i] = pixels[3].imag();

          }  // end for terms
        }    // end for pixels

        // Update aterm index
        aterm_idx_previous = aterm_idx_current;
      }

      // Iterate all channels
      for (unsigned int chan = channel_begin; chan < channel_end; chan++) {
        // Load phasor
        float phasor_real[nr_pixels] __attribute__((aligned((ALIGNMENT))));
        float phasor_imag[nr_pixels] __attribute__((aligned((ALIGNMENT))));
        for (unsigned i = 0; i < nr_pixels; i++) {
          size_t idx =
              index_phasors(nr_channels, subgrid_size, time_idx, chan, i);
          std::complex<float> phasor = phasors[idx];
          phasor_real[i] = phasor.real();
          phasor_imag[i] = phasor.imag();
        }

        // Compute visibilities
        float sums_real[nr_polarizations][nr_terms + 1];
        float sums_imag[nr_polarizations][nr_terms + 1];

        for (unsigned int term_nr = 0; term_nr < (nr_terms + 1); term_nr++) {
          std::complex<float> sum[nr_polarizations]
              __attribute__((aligned(ALIGNMENT)));

          compute_reduction(nr_pixels, &pixels_xx_real[term_nr * nr_pixels],
                            &pixels_xy_real[term_nr * nr_pixels],
                            &pixels_yx_real[term_nr * nr_pixels],
                            &pixels_yy_real[term_nr * nr_pixels],
                            &pixels_xx_imag[term_nr * nr_pixels],
                            &pixels_xy_imag[term_nr * nr_pixels],
                            &pixels_yx_imag[term_nr * nr_pixels],
                            &pixels_yy_imag[term_nr * nr_pixels], phasor_real,
                            phasor_imag, sum);

          // Store and scale sums
          const float scale = 1.0f / nr_pixels;
          for (unsigned pol = 0; pol < nr_polarizations; pol++) {
            sums_real[pol][term_nr] = sum[pol].real() * scale;
            sums_imag[pol][term_nr] = sum[pol].imag() * scale;
          }
        }

        // Compute residual visibilities
        float visibility_res_real[nr_polarizations];
        float visibility_res_imag[nr_polarizations];
        for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
          int chan_idx = chan;
          size_t vis_idx = index_visibility(nr_polarizations, nr_channels,
                                            time_idx, chan_idx, pol);
          visibility_res_real[pol] =
              visibilities[vis_idx].real() - sums_real[pol][nr_terms];
          visibility_res_imag[pol] =
              visibilities[vis_idx].imag() - sums_imag[pol][nr_terms];
        }

        // Update local residual and gradient
        for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
          int chan_idx = chan;
          size_t vis_idx = index_visibility(nr_polarizations, nr_channels,
                                            time_idx, chan_idx, pol);
          residual_local(s) +=
              weights[vis_idx] *
              (visibility_res_real[pol] * visibility_res_real[pol] +
               visibility_res_imag[pol] * visibility_res_imag[pol]);
          for (unsigned int term_nr0 = 0; term_nr0 < nr_terms; term_nr0++) {
            gradient_local(s, aterm_idx_current, term_nr0) +=
                weights[vis_idx] *
                (sums_real[pol][term_nr0] * visibility_res_real[pol] +
                 sums_imag[pol][term_nr0] * visibility_res_imag[pol]);
          }
        }

        // Update local hessian
        if (hessian) {
          for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
            int chan_idx = chan;
            size_t vis_idx = index_visibility(nr_polarizations, nr_channels,
                                              time_idx, chan_idx, pol);
            for (unsigned int term_nr1 = 0; term_nr1 < nr_terms; term_nr1++) {
              for (unsigned int term_nr0 = 0; term_nr0 < nr_terms; term_nr0++) {
                hessian_local(s, aterm_idx_current, term_nr1, term_nr0) +=
                    weights[vis_idx] *
                    (sums_real[pol][term_nr0] * sums_real[pol][term_nr1] +
                     sums_imag[pol][term_nr0] * sums_imag[pol][term_nr1]);
              }
            }
          }
        }
      }  // end for channel
    }    // end for time

    std::free(pixels_xx_real);
    std::free(pixels_xy_real);
    std::free(pixels_yx_real);
    std::free(pixels_yy_real);
    std::free(pixels_xx_imag);
    std::free(pixels_xy_imag);
    std::free(pixels_yx_imag);
    std::free(pixels_yy_imag);
  }  // end #pragma parallel

  // Update global residual
  for (unsigned int s = 0; s < nr_subgrids; s++) {
    *residual += residual_local(s);
  }

  // Update global gradient
  for (unsigned int s = 0; s < nr_subgrids; s++) {
    for (unsigned int aterm_idx = 0; aterm_idx < nr_time_slots; aterm_idx++) {
      for (unsigned int i = 0; i < nr_terms; i++) {
        unsigned idx = aterm_idx * nr_terms + i;
        gradient[idx] += gradient_local(s, aterm_idx, i);
      }
    }
  }

  // Update global hessian
  if (hessian) {
    for (unsigned int s = 0; s < nr_subgrids; s++) {
      for (unsigned int aterm_idx = 0; aterm_idx < nr_time_slots; aterm_idx++) {
        for (unsigned int term_nr1 = 0; term_nr1 < nr_terms; term_nr1++) {
          for (unsigned int term_nr0 = 0; term_nr0 < nr_terms; term_nr0++) {
            unsigned idx = aterm_idx * nr_terms * nr_terms +
                           term_nr1 * nr_terms + term_nr0;
            hessian[idx] += hessian_local(s, aterm_idx, term_nr1, term_nr0);
          }
        }
      }
    }
  }
}  // end kernel_calibrate

void kernel_calibrate_cost(
    const unsigned int nr_subgrids, const unsigned int nr_polarizations,
    const unsigned long grid_size, const unsigned int subgrid_size,
    const float image_size, const float w_step_in_lambda,
    const float* __restrict__ shift, const unsigned int nr_channels,
    const unsigned int start_subgrid, const unsigned int offset_subgrid,
    const unsigned int nr_channel_blocks, const unsigned int nr_stations,
    const unsigned int nr_terms, const unsigned int nr_time_slots,
    const idg::UVW<float>* uvw, const float* wavenumbers,
    std::complex<float>* visibilities, const float* weights,
    const std::complex<float>* aterms, const unsigned int* aterm_indices,
    const idg::Metadata* metadata, const std::complex<float>* subgrid,
    const std::complex<float>* phasors, double* residual) {
#if defined(USE_LOOKUP)
  initialize_lookup();
#endif

  assert(nr_channel_blocks > 0);
  // make sure we cane divide the total channels equally
  assert(nr_channels % nr_channel_blocks == 0);
  const unsigned int nr_channels_per_block = nr_channels / nr_channel_blocks;

  // Initialize local residual
  auto residual_local = xt::xtensor<double, 1>::from_shape({nr_subgrids});
  residual_local.fill(0.0);

  // iterate over channel blocks
  for (unsigned int channel_block = 0; channel_block < nr_channel_blocks;
       channel_block++) {
// Iterate all subgrids
#pragma omp parallel for schedule(guided)
    for (unsigned int s = start_subgrid; s < nr_subgrids; s += offset_subgrid) {
      // Load metadata
      const idg::Metadata m = metadata[s];
      const unsigned int time_offset = m.time_index;
      const unsigned int nr_timesteps = m.nr_timesteps;
      const unsigned int station1 = m.baseline.station1;
      const unsigned int station2 = m.baseline.station2;

      /* valid channels for this block are
       * channel_block*nr_channels_per_block ...
       * channel_block*channels_per_bloc+nr_channels_per_block*/
      if ((channel_block * nr_channels_per_block >
           static_cast<unsigned>(m.channel_end)) or
          (channel_block * nr_channels_per_block + nr_channels_per_block <
           static_cast<unsigned>(m.channel_begin))) {
        continue;
      }

      const unsigned int channel_begin = std::max<unsigned int>(
          m.channel_begin, channel_block * nr_channels_per_block);
      const unsigned int channel_end = std::min<unsigned int>(
          m.channel_end,
          channel_block * nr_channels_per_block + nr_channels_per_block);

      if (channel_begin >= channel_end) {
        continue;
      }

      // Initialize aterm index to first timestep
      unsigned int aterm_idx_previous = aterm_indices[time_offset];

      // Storage
      unsigned nr_pixels = subgrid_size * subgrid_size;

      float* pixels_xx_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_xy_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yx_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yy_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_xx_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_xy_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yx_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yy_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));

      assert(pixels_xx_real);
      assert(pixels_xy_real);
      assert(pixels_yx_real);
      assert(pixels_yy_real);
      assert(pixels_xx_imag);
      assert(pixels_xy_imag);
      assert(pixels_yx_imag);
      assert(pixels_yy_imag);

      // Iterate all timesteps
      for (unsigned int time = 0; time < nr_timesteps; time++) {
        int time_idx = time_offset + time;

        // Get aterm indices for current timestep
        const unsigned int aterm_idx_current =
            aterm_indices[time_offset + time];

        // Determine whether aterm has changed
        bool aterm_changed = aterm_idx_previous != aterm_idx_current;

        if (time == 0 || aterm_changed) {
          // Apply aterm to subgrid
          for (unsigned i = 0; i < nr_pixels; i++) {
            int y = i / subgrid_size;
            int x = i % subgrid_size;

            // Compute shifted position in subgrid
            int x_src = (x + (subgrid_size / 2)) % subgrid_size;
            int y_src = (y + (subgrid_size / 2)) % subgrid_size;

            // Load pixel values
            std::complex<float> pixels[nr_polarizations];
            for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
              size_t src_idx = index_subgrid(nr_polarizations, subgrid_size, s,
                                             pol, y_src, x_src);
              pixels[pol] = subgrid[src_idx];
            }

            // Get pointer to first aterm
            std::complex<float>* aterm1_ptr;

            unsigned int station1_idx = index_aterm_channel_block(
                channel_block, nr_time_slots, subgrid_size, nr_polarizations,
                nr_stations, aterm_idx_current, station1, y, x, 0);
            aterm1_ptr = (std::complex<float>*)&aterms[station1_idx];

            // Get pointer to second aterm
            unsigned int station2_idx = index_aterm_channel_block(
                channel_block, nr_time_slots, subgrid_size, nr_polarizations,
                nr_stations, aterm_idx_current, station2, y, x, 0);
            std::complex<float>* aterm2_ptr =
                (std::complex<float>*)&aterms[station2_idx];

            // Apply aterm
            apply_aterm_degridder(pixels, aterm1_ptr, aterm2_ptr);

            // Store pixels
            pixels_xx_real[i] = pixels[0].real();
            pixels_xy_real[i] = pixels[1].real();
            pixels_yx_real[i] = pixels[2].real();
            pixels_yy_real[i] = pixels[3].real();
            pixels_xx_imag[i] = pixels[0].imag();
            pixels_xy_imag[i] = pixels[1].imag();
            pixels_yx_imag[i] = pixels[2].imag();
            pixels_yy_imag[i] = pixels[3].imag();

          }  // end for pixels

          // Update aterm index
          aterm_idx_previous = aterm_idx_current;
        }

        // Iterate all channels
        for (unsigned int chan = channel_begin; chan < channel_end; chan++) {
          // Load phasor
          float phasor_real[nr_pixels] __attribute__((aligned((ALIGNMENT))));
          float phasor_imag[nr_pixels] __attribute__((aligned((ALIGNMENT))));
          for (unsigned i = 0; i < nr_pixels; i++) {
            size_t idx =
                index_phasors(nr_channels, subgrid_size, time_idx, chan, i);
            std::complex<float> phasor = phasors[idx];
            phasor_real[i] = phasor.real();
            phasor_imag[i] = phasor.imag();
          }

          // Compute visibilities
          float sums_real[nr_polarizations];
          float sums_imag[nr_polarizations];

          std::complex<float> sum[nr_polarizations]
              __attribute__((aligned(ALIGNMENT)));

          compute_reduction(nr_pixels, pixels_xx_real, pixels_xy_real,
                            pixels_yx_real, pixels_yy_real, pixels_xx_imag,
                            pixels_xy_imag, pixels_yx_imag, pixels_yy_imag,
                            phasor_real, phasor_imag, sum);

          // Store and scale sums
          const float scale = 1.0f / nr_pixels;
          for (unsigned pol = 0; pol < nr_polarizations; pol++) {
            sums_real[pol] = sum[pol].real() * scale;
            sums_imag[pol] = sum[pol].imag() * scale;
          }

          // Compute residual visibilities
          float visibility_res_real[nr_polarizations];
          float visibility_res_imag[nr_polarizations];
          for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
            int chan_idx = chan;
            size_t vis_idx = index_visibility(nr_polarizations, nr_channels,
                                              time_idx, chan_idx, pol);
            visibility_res_real[pol] =
                visibilities[vis_idx].real() - sums_real[pol];
            visibility_res_imag[pol] =
                visibilities[vis_idx].imag() - sums_imag[pol];
          }

          // Update local residual
          for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
            int chan_idx = chan;
            size_t vis_idx = index_visibility(nr_polarizations, nr_channels,
                                              time_idx, chan_idx, pol);
            residual_local(s) +=
                weights[vis_idx] *
                (visibility_res_real[pol] * visibility_res_real[pol] +
                 visibility_res_imag[pol] * visibility_res_imag[pol]);
          }
        }  // end for channel
      }    // end for time

      std::free(pixels_xx_real);
      std::free(pixels_xy_real);
      std::free(pixels_yx_real);
      std::free(pixels_yy_real);
      std::free(pixels_xx_imag);
      std::free(pixels_xy_imag);
      std::free(pixels_yx_imag);
      std::free(pixels_yy_imag);
    }  // end #pragma parallel
  }    //  end for channel blocks

  // Update global residual
  for (unsigned int s = start_subgrid; s < nr_subgrids; s += offset_subgrid) {
    *residual += residual_local(s);
  }
}  // end kernel_calibrate_cost

void kernel_calibrate_gradient(
    const unsigned int nr_subgrids, const unsigned int nr_polarizations,
    const unsigned long grid_size, const unsigned int subgrid_size,
    const float image_size, const float w_step_in_lambda,
    const float* __restrict__ shift, const unsigned int nr_channels,
    const unsigned int start_subgrid, const unsigned int offset_subgrid,
    const unsigned int nr_channel_blocks, const unsigned int nr_stations,
    const unsigned int nr_terms, const unsigned int nr_time_slots,
    const idg::UVW<float>* uvw, const float* wavenumbers,
    std::complex<float>* visibilities, const float* weights,
    const std::complex<float>* aterms,
    const std::complex<float>* aterm_derivatives,
    const unsigned int* aterm_indices, const idg::Metadata* metadata,
    const std::complex<float>* subgrid, const std::complex<float>* phasors,
    double* gradient, double* residual) {
#if defined(USE_LOOKUP)
  initialize_lookup();
#endif

  assert(nr_channel_blocks > 0);
  assert(nr_polarizations == 4);
  // make sure we cane divide the total channels equally
  assert(nr_channels % nr_channel_blocks == 0);
  const unsigned int nr_channels_per_block = nr_channels / nr_channel_blocks;

  // Initialize local gradient
  auto gradient_local = xt::xtensor<double, 3>::from_shape(
      {nr_subgrids * nr_channel_blocks, nr_time_slots, nr_terms});
  gradient_local.fill(0.0);

  // iterate over channel blocks
  for (unsigned int channel_block = 0; channel_block < nr_channel_blocks;
       channel_block++) {
// Iterate all subgrids
#pragma omp parallel for schedule(guided)
    for (unsigned int s = start_subgrid; s < nr_subgrids; s += offset_subgrid) {
      // Load metadata
      const idg::Metadata m = metadata[s];
      const unsigned int time_offset = m.time_index;
      const unsigned int nr_timesteps = m.nr_timesteps;
      const unsigned int station1 = m.baseline.station1;
      const unsigned int station2 = m.baseline.station2;

      /* valid channels for this block,minibatch are
       * channel_block*nr_channels_per_block...
       * channel_block*channels_per_bloc+nr_channels_per_block*/
      if ((channel_block * nr_channels_per_block >
           static_cast<unsigned>(m.channel_end)) or
          (channel_block * nr_channels_per_block + nr_channels_per_block <
           static_cast<unsigned>(m.channel_begin))) {
        continue;
      }

      const unsigned int channel_begin = std::max<unsigned int>(
          m.channel_begin, channel_block * nr_channels_per_block);
      const unsigned int channel_end = std::min<unsigned int>(
          m.channel_end,
          channel_block * nr_channels_per_block + nr_channels_per_block);
      if (channel_begin >= channel_end) {
        continue;
      }

      // Initialize aterm index to first timestep
      unsigned int aterm_idx_previous = aterm_indices[time_offset];

      // Storage
      unsigned nr_pixels = subgrid_size * subgrid_size;

      float* pixels_xx_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_xy_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yx_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yy_real = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_xx_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_xy_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yx_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));
      float* pixels_yy_imag = static_cast<float*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * sizeof(float)));

      std::complex<float>* subgrid_residual = static_cast<std::complex<float>*>(
          std::aligned_alloc(ALIGNMENT, nr_pixels * nr_polarizations *
                                            sizeof(std::complex<float>)));

      assert(pixels_xx_real);
      assert(pixels_xy_real);
      assert(pixels_yx_real);
      assert(pixels_yy_real);
      assert(pixels_xx_imag);
      assert(pixels_xy_imag);
      assert(pixels_yx_imag);
      assert(pixels_yy_imag);

      // Storage for Aterm^H x pixel x Aterm calculation
      float* aterm_vec = static_cast<float*>(std::aligned_alloc(
          ALIGNMENT, 2 * nr_pixels * nr_polarizations * sizeof(float)));
      float* pixels_vec = static_cast<float*>(std::aligned_alloc(
          ALIGNMENT, 2 * nr_pixels * nr_polarizations * sizeof(float)));
      float* pixels_residual_vec = static_cast<float*>(std::aligned_alloc(
          ALIGNMENT, 2 * nr_pixels * nr_polarizations * sizeof(float)));
      float* pixels_residual_vec1 = static_cast<float*>(std::aligned_alloc(
          ALIGNMENT, 2 * nr_pixels * nr_polarizations * sizeof(float)));

      assert(aterm_vec);
      assert(pixels_vec);
      assert(pixels_residual_vec);
      assert(pixels_residual_vec1);

      // Iterate all timesteps
      for (unsigned int time = 0; time <= nr_timesteps; time++) {
        int time_idx = time_offset + time;

        // Get aterm indices for current timestep
        const unsigned int aterm_idx_current =
            (time < nr_timesteps) ? aterm_indices[time_offset + time] : -1;

        // Determine whether aterm has changed
        bool aterm_changed = aterm_idx_previous != aterm_idx_current;

        if (time > 0 && aterm_changed) {
          // Flush subgrid_residual to derivatives

          // Load pixel values
          for (unsigned i = 0; i < nr_pixels; i++) {
            const int y = i / subgrid_size;
            const int x = i % subgrid_size;

            // Compute shifted position in subgrid
            const int x_src = (x + (subgrid_size / 2)) % subgrid_size;
            const int y_src = (y + (subgrid_size / 2)) % subgrid_size;

            size_t src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 0,
                                           y_src, x_src);
            pixels_vec[i * 2 * nr_polarizations + 0] = subgrid[src_idx].real();
            pixels_vec[i * 2 * nr_polarizations + 1] = subgrid[src_idx].imag();
            src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 1, y_src,
                                    x_src);
            pixels_vec[i * 2 * nr_polarizations + 2] = subgrid[src_idx].real();
            pixels_vec[i * 2 * nr_polarizations + 3] = subgrid[src_idx].imag();
            src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 2, y_src,
                                    x_src);
            pixels_vec[i * 2 * nr_polarizations + 4] = subgrid[src_idx].real();
            pixels_vec[i * 2 * nr_polarizations + 5] = subgrid[src_idx].imag();
            src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 3, y_src,
                                    x_src);
            pixels_vec[i * 2 * nr_polarizations + 6] = subgrid[src_idx].real();
            pixels_vec[i * 2 * nr_polarizations + 7] = subgrid[src_idx].imag();
          }

          // Load subgrid residual
#pragma GCC ivdep
          for (unsigned i = 0; i < nr_pixels; i++) {
#pragma GCC unroll 4  // nr_polarizations==4
            for (unsigned pol = 0; pol < nr_polarizations; pol++) {
              pixels_residual_vec[i * 2 * nr_polarizations + 2 * pol + 0] =
                  subgrid_residual[i * nr_polarizations + pol].real();
              pixels_residual_vec[i * 2 * nr_polarizations + 2 * pol + 1] =
                  subgrid_residual[i * nr_polarizations + pol].imag();
            }
          }

#pragma GCC ivdep
          for (unsigned i = 0; i < nr_pixels; i++) {
            const int y = i / subgrid_size;
            const int x = i % subgrid_size;

            // Get second aterm
            unsigned int station2_idx = index_aterm_channel_block(
                channel_block, nr_time_slots, subgrid_size, nr_polarizations,
                nr_stations, aterm_idx_previous, station2, y, x, 0);
#pragma GCC unroll 4  // nr_polarizations==4
            for (unsigned pol = 0; pol < nr_polarizations; pol++) {
              aterm_vec[i * 2 * nr_polarizations + 2 * pol + 0] =
                  aterms[station2_idx + pol].real();
              aterm_vec[i * 2 * nr_polarizations + 2 * pol + 1] =
                  aterms[station2_idx + pol].imag();
            }
          }

#pragma GCC ivdep
          for (unsigned i = 0; i < nr_pixels; i++) {
            // P<= P x A
            apply_aterm_P_A(&pixels_residual_vec[i * 2 * nr_polarizations],
                            &aterm_vec[i * 2 * nr_polarizations]);
          }

          for (unsigned int term_nr = 0; term_nr < nr_terms; term_nr++) {
            // Get first aterm (store as A^H)
#pragma GCC ivdep
            for (unsigned i = 0; i < nr_pixels; i++) {
              const int y = i / subgrid_size;
              const int x = i % subgrid_size;

              unsigned int station1_idx = index_aterm_channel_block(
                  channel_block, nr_time_slots, subgrid_size, nr_polarizations,
                  nr_terms, aterm_idx_previous, term_nr, y, x, 0);
              const unsigned aterm_indices[4] = {0, 4, 2, 6};
#pragma GCC unroll 4  // nr_polarizations==4
              for (unsigned pol = 0; pol < nr_polarizations; pol++) {
                const unsigned aterm_index = aterm_indices[pol];
                aterm_vec[i * 2 * nr_polarizations + aterm_index + 0] =
                    aterm_derivatives[station1_idx + pol].real();
                aterm_vec[i * 2 * nr_polarizations + aterm_index + 1] =
                    -aterm_derivatives[station1_idx + pol].imag();
              }
            }

            // Apply aterm
            // pixels_residual1 <= A1^H * pixels_residual * A2
#pragma GCC ivdep
            for (unsigned i = 0; i < nr_pixels; i++) {
              // P1 <= A^H x P (Note A^H already stored)
              apply_aterm_A_P(&pixels_residual_vec1[i * 2 * nr_polarizations],
                              &pixels_residual_vec[i * 2 * nr_polarizations],
                              &aterm_vec[i * 2 * nr_polarizations]);
            }

            const float scale = 1.0f / nr_pixels;
            float pixel_sum = 0.0f;
#pragma GCC ivdep
            for (unsigned i = 0; i < nr_pixels; i++) {
              // Add pixels to derivatives
#pragma GCC unroll 4  // nr_polarizations==4
              for (unsigned pol = 0; pol < nr_polarizations; pol++) {
                pixel_sum +=
                    pixels_vec[i * 2 * nr_polarizations + 2 * pol] *
                        pixels_residual_vec1[i * 2 * nr_polarizations +
                                             2 * pol] +
                    pixels_vec[i * 2 * nr_polarizations + 2 * pol + 1] *
                        pixels_residual_vec1[i * 2 * nr_polarizations +
                                             2 * pol + 1];
              }
            }

            gradient_local(s + channel_block * nr_subgrids, aterm_idx_previous,
                           term_nr) = scale * pixel_sum;
          }
        }

        if (time == nr_timesteps) break;

        if (time == 0 || aterm_changed) {
          memset(static_cast<void*>(subgrid_residual), 0,
                 nr_pixels * nr_polarizations * sizeof(std::complex<float>));
          // Apply aterm to subgrid
          for (unsigned i = 0; i < nr_pixels; i++) {
            const int y = i / subgrid_size;
            const int x = i % subgrid_size;

            // Compute shifted position in subgrid
            const int x_src = (x + (subgrid_size / 2)) % subgrid_size;
            const int y_src = (y + (subgrid_size / 2)) % subgrid_size;
            // Load pixel values
            std::complex<float> pixels[nr_polarizations]
                __attribute__((aligned(ALIGNMENT)));
            size_t src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 0,
                                           y_src, x_src);
            pixels[0] = subgrid[src_idx];
            src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 1, y_src,
                                    x_src);
            pixels[1] = subgrid[src_idx];
            src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 2, y_src,
                                    x_src);
            pixels[2] = subgrid[src_idx];
            src_idx = index_subgrid(nr_polarizations, subgrid_size, s, 3, y_src,
                                    x_src);
            pixels[3] = subgrid[src_idx];

            // Get pointer to first aterm
            std::complex<float>* aterm1_ptr;

            unsigned int station1_idx = index_aterm_channel_block(
                channel_block, nr_time_slots, subgrid_size, nr_polarizations,
                nr_stations, aterm_idx_current, station1, y, x, 0);
            aterm1_ptr = (std::complex<float>*)&aterms[station1_idx];

            // Get pointer to second aterm
            unsigned int station2_idx = index_aterm_channel_block(
                channel_block, nr_time_slots, subgrid_size, nr_polarizations,
                nr_stations, aterm_idx_current, station2, y, x, 0);
            std::complex<float>* aterm2_ptr =
                (std::complex<float>*)&aterms[station2_idx];

            // Apply aterm
            apply_aterm_degridder(pixels, aterm1_ptr, aterm2_ptr);

            // Store pixels
            pixels_xx_real[i] = pixels[0].real();
            pixels_xy_real[i] = pixels[1].real();
            pixels_yx_real[i] = pixels[2].real();
            pixels_yy_real[i] = pixels[3].real();
            pixels_xx_imag[i] = pixels[0].imag();
            pixels_xy_imag[i] = pixels[1].imag();
            pixels_yx_imag[i] = pixels[2].imag();
            pixels_yy_imag[i] = pixels[3].imag();

          }  // end for pixels

          // Update aterm index
          aterm_idx_previous = aterm_idx_current;
        }

        // Iterate all channels
        for (unsigned int chan = channel_begin; chan < channel_end; chan++) {
          // Load phasor
          float phasor_real[nr_pixels] __attribute__((aligned((ALIGNMENT))));
          float phasor_imag[nr_pixels] __attribute__((aligned((ALIGNMENT))));
          for (unsigned i = 0; i < nr_pixels; i++) {
            size_t idx =
                index_phasors(nr_channels, subgrid_size, time_idx, chan, i);
            std::complex<float> phasor = phasors[idx];
            phasor_real[i] = phasor.real();
            phasor_imag[i] = phasor.imag();
          }

          // Compute visibilities
          float sums_real[nr_polarizations];
          float sums_imag[nr_polarizations];

          std::complex<float> sum[nr_polarizations]
              __attribute__((aligned(ALIGNMENT)));

          compute_reduction(nr_pixels, pixels_xx_real, pixels_xy_real,
                            pixels_yx_real, pixels_yy_real, pixels_xx_imag,
                            pixels_xy_imag, pixels_yx_imag, pixels_yy_imag,
                            phasor_real, phasor_imag, sum);

          // Store and scale sums
          const float scale = 1.0f / nr_pixels;
          for (unsigned pol = 0; pol < nr_polarizations; pol++) {
            sums_real[pol] = sum[pol].real() * scale;
            sums_imag[pol] = sum[pol].imag() * scale;
          }

          // Compute residual visibilities
          float visibility_res_real[nr_polarizations];
          float visibility_res_imag[nr_polarizations];
          for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
            int chan_idx = chan;
            size_t vis_idx = index_visibility(nr_polarizations, nr_channels,
                                              time_idx, chan_idx, pol);
            visibility_res_real[pol] =
                (visibilities[vis_idx].real() - sums_real[pol]) *
                weights[vis_idx];
            visibility_res_imag[pol] =
                (visibilities[vis_idx].imag() - sums_imag[pol]) *
                weights[vis_idx];
          }

          // grid residual visibilities
          for (unsigned i = 0; i < nr_pixels; i++) {
            size_t idx =
                index_phasors(nr_channels, subgrid_size, time_idx, chan, i);
            std::complex<float> phasor = phasors[idx];
            for (unsigned int pol = 0; pol < nr_polarizations; pol++) {
              std::complex<float> visibility_res(visibility_res_real[pol],
                                                 visibility_res_imag[pol]);
              subgrid_residual[i * nr_polarizations + pol] +=
                  visibility_res * std::conj(phasor);
            }
          }
        }  // end for channel
      }    // end for time

      std::free(subgrid_residual);
      std::free(pixels_xx_real);
      std::free(pixels_xy_real);
      std::free(pixels_yx_real);
      std::free(pixels_yy_real);
      std::free(pixels_xx_imag);
      std::free(pixels_xy_imag);
      std::free(pixels_yx_imag);
      std::free(pixels_yy_imag);
      std::free(aterm_vec);
      std::free(pixels_vec);
      std::free(pixels_residual_vec);
      std::free(pixels_residual_vec1);
    }  // end #pragma parallel
  }    // end for channel block

  // Update global gradient
  // global gradient shape nr_channel_blocks x nr_timeslots x nr_terms
  for (unsigned int channel_block = 0; channel_block < nr_channel_blocks;
       channel_block++) {
    for (unsigned int s = start_subgrid; s < nr_subgrids; s += offset_subgrid) {
      for (unsigned int aterm_idx = 0; aterm_idx < nr_time_slots; aterm_idx++) {
        for (unsigned int i = 0; i < nr_terms; i++) {
          unsigned idx = aterm_idx * nr_terms + i;
          gradient[idx + channel_block * nr_time_slots * nr_terms] +=
              gradient_local(s + channel_block * nr_subgrids, aterm_idx, i);
        }
      }
    }
  }
}  // end kernel_calibrate_gradient

void kernel_phasor(const int nr_subgrids, const long grid_size,
                   const int subgrid_size, const float image_size,
                   const float w_step_in_lambda,
                   const float* __restrict__ shift, const int nr_channels,
                   const idg::UVW<float>* uvw, const float* wavenumbers,
                   const idg::Metadata* metadata,
                   std::complex<float>* phasors) {
#if defined(USE_LOOKUP)
  initialize_lookup();
#endif

  // Compute l,m,n
  const unsigned nr_pixels = subgrid_size * subgrid_size;
  float l_[nr_pixels];
  float m_[nr_pixels];
  float n_[nr_pixels];

  for (unsigned i = 0; i < nr_pixels; i++) {
    int y = i / subgrid_size;
    int x = i % subgrid_size;

    l_[i] = compute_l(x, subgrid_size, image_size);
    m_[i] = compute_m(y, subgrid_size, image_size);
    n_[i] = compute_n(l_[i], m_[i], shift);
  }

// Iterate all subgrids
#pragma omp parallel for schedule(dynamic)
  for (int s = 0; s < nr_subgrids; s++) {
    // Load metadata
    const idg::Metadata m = metadata[s];
    const int time_offset = m.time_index;
    const int nr_timesteps = m.nr_timesteps;
    const unsigned int channel_begin = m.channel_begin;
    const unsigned int channel_end = m.channel_end;
    const int x_coordinate = m.coordinate.x;
    const int y_coordinate = m.coordinate.y;
    const float w_offset_in_lambda = w_step_in_lambda * (m.coordinate.z + 0.5);

    // Compute u and v offset in wavelenghts
    const float u_offset = (x_coordinate + subgrid_size / 2 - grid_size / 2) *
                           (2 * M_PI / image_size);
    const float v_offset = (y_coordinate + subgrid_size / 2 - grid_size / 2) *
                           (2 * M_PI / image_size);
    const float w_offset = 2 * M_PI * w_offset_in_lambda;

    float phase_offset[nr_pixels];

    // Iterate all timesteps
    for (int time = 0; time < nr_timesteps; time++) {
      int time_idx = time_offset + time;

      // Load UVW coordinates
      float u = uvw[time_offset + time].u;
      float v = uvw[time_offset + time].v;
      float w = uvw[time_offset + time].w;

      float phase_index[nr_pixels];

      for (unsigned i = 0; i < nr_pixels; i++) {
        // Compute phase index
        phase_index[i] = u * l_[i] + v * m_[i] + w * n_[i];

        // Compute phase offset
        if (time == 0) {
          phase_offset[i] =
              u_offset * l_[i] + v_offset * m_[i] + w_offset * n_[i];
        }
      }

      // Iterate all channels
      for (unsigned int chan = channel_begin; chan < channel_end; chan++) {
        // Compute phase
        float phase[nr_pixels];
        for (unsigned i = 0; i < nr_pixels; i++) {
          phase[i] = (phase_index[i] * wavenumbers[chan]) - phase_offset[i];
        }

        // Compute phasor
        float phasor_real[nr_pixels] __attribute__((aligned((ALIGNMENT))));
        ;
        float phasor_imag[nr_pixels] __attribute__((aligned((ALIGNMENT))));
        ;
        compute_sincos(nr_pixels, phase, phasor_imag, phasor_real);

        // Store phasor
        for (unsigned i = 0; i < nr_pixels; i++) {
          size_t idx =
              index_phasors(nr_channels, subgrid_size, time_idx, chan, i);
          phasors[idx] = {phasor_real[i], phasor_imag[i]};
        }
      }  // end for channel
    }    // end for time
  }      // end #pragma parallel
}  // end kernel_phasor

#endif /* not defined(__PPC__) */

}  // end namespace optimized
}  // end namespace cpu
}  // end namespace kernel
}  // end namespace idg
