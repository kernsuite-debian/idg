// Copyright (C) 2025 ASTRON (Netherlands Institute for Radio Astronomy)
// SPDX-License-Identifier: GPL-3.0-or-later

#include <pybind11/pybind11.h>
#define FORCE_IMPORT_ARRAY
#include <xtensor-blas/xlinalg.hpp>
#include <xtensor-python/pyarray.hpp>
#include <xtensor-python/pytensor.hpp>
#include <xtensor/xview.hpp>
#include <xtensor/xio.hpp>

#include <Dirac.h>
#undef complex

#include "idg-common.h"

namespace py = pybind11;

struct lbfgs_idgcal_rapthor_data {
  idg::proxy::Proxy* proxy;
  const aocommon::xt::Span<double, 4>& amp_basis1;
  const aocommon::xt::Span<double, 4>& amp_basis2;
  const aocommon::xt::Span<double, 4>& slow_phase_basis1;
  const aocommon::xt::Span<double, 4>& slow_phase_basis2;
  const aocommon::xt::Span<double, 4>& phase_basis;
  const aocommon::xt::Span<double, 2>& antenna_constraint;
  // following are intermediate storage
  aocommon::xt::Span<float, 5>& aterm_amp_x;
  aocommon::xt::Span<float, 5>& aterm_amp_y;
  aocommon::xt::Span<float, 5>& aterm_phase_x;
  aocommon::xt::Span<float, 5>& aterm_phase_y;
  aocommon::xt::Span<std::complex<float>, 5>& aterm_exp_x;
  aocommon::xt::Span<std::complex<float>, 5>& aterm_exp_y;
  // following two are the ones used in const/grad
  aocommon::xt::Span<idg::Matrix2x2<std::complex<float>>, 5>& aterm;
  aocommon::xt::Span<idg::Matrix2x2<std::complex<float>>, 5>& aterm_deriv;
  aocommon::xt::Span<float, 5>& phase;
  // gradient is not used in cost calculation
  aocommon::xt::Span<double, 3>& local_gradient;
  // following are fields in m_cache_state
  size_t nr_polarizations;
  // following are from input (python) side
  size_t nr_channels;
  size_t nr_channel_blocks;
  size_t subgrid_size;
  size_t nr_antennas;
  size_t nr_timeslots;
  size_t nr_amp_terms;
  size_t nr_phase_terms;
  size_t nr_correlations;
  persistent_data_t* ptdata{nullptr};
};

void do_calc_amp_phase(const int nr_channel_blocks, const int nr_phase_updates,
                       const int subgrid_size, const int nr_antennas,
                       const int nr_terms, const int nr_amp_terms,
                       const int nr_phase_terms,
                       aocommon::xt::Span<double, 3>& parameters,
                       const aocommon::xt::Span<double, 4>& amp_basis1,
                       const aocommon::xt::Span<double, 4>& amp_basis2,
                       const aocommon::xt::Span<double, 4>& slow_phase_basis1,
                       const aocommon::xt::Span<double, 4>& slow_phase_basis2,
                       const aocommon::xt::Span<double, 4>& phase_basis,
                       aocommon::xt::Span<float, 5>& aterm_amp_x,
                       aocommon::xt::Span<float, 5>& aterm_amp_y,
                       aocommon::xt::Span<float, 5>& aterm_phase_x,
                       aocommon::xt::Span<float, 5>& aterm_phase_y,
                       aocommon::xt::Span<float, 5>& phase) {
  /*
   * sizes of amp_basis{1|2}, slow_phase_basis{1|2} :
   * nr_amp_terms x (subgrid_size x subgrid_size ) x corr(=4),
   *
   * size of phase_basis: nr_phase_terms x (grid x grid) x corr(=4),
   *
   * sizes of aterm_amp_{x|y}, aterm_phase_{x|y}, phase :
   * nr_channel_blocks x nr_phase_updates x nr_antennas x subgrid_size x
   * subgrid_size
   *
   * size of parameters:
   * nr_channel_blocks x  nr_antennas x nr_terms,
   * where nr_terms = 4* nr_amp_terms + nr_phase_terms * nr_phase_updates
   * Only the 4*nr_amp_terms are used for amplitude calculation
   */

  for (size_t i = 0; i < (size_t)nr_channel_blocks; i++) {
    for (size_t j = 0; j < (size_t)nr_antennas; j++) {
#pragma omp parallel for collapse(2)
      for (size_t k = 0; k < (size_t)subgrid_size; k++) {
        for (size_t l = 0; l < (size_t)subgrid_size; l++) {
          double product1 = 0.0;
          double product2 = 0.0;
          double product3 = 0.0;
          double product4 = 0.0;
#pragma GCC ivdep
          for (size_t m = 0; m < (size_t)nr_amp_terms; m++) {
            // 0 for only using XX correlation of basis (common basis for all
            // corr)
            product1 += parameters(i, j, m) * amp_basis1(m, k, l, 0);  // XX
            product2 += parameters(i, j, m + nr_amp_terms) *
                        amp_basis2(m, k, l, 3);  // YY
            product3 += parameters(i, j, m + 2 * nr_amp_terms) *
                        slow_phase_basis1(m, k, l, 0);  // XX
            product4 += parameters(i, j, m + 3 * nr_amp_terms) *
                        slow_phase_basis2(m, k, l, 3);  // YY
          }

#pragma GCC ivdep
          for (size_t p = 0; p < (size_t)nr_phase_updates; p++) {
            aterm_amp_x(i, p, j, k, l) = (float)product1;
            aterm_amp_y(i, p, j, k, l) = (float)product2;
            aterm_phase_x(i, p, j, k, l) = (float)product3;
            aterm_phase_y(i, p, j, k, l) = (float)product4;
          }

          for (size_t p = 0; p < (size_t)nr_phase_updates; p++) {
            double product = 0.0;
            for (size_t m = 0; m < (size_t)nr_phase_terms; m++) {
              product +=
                  parameters(i, j, 4 * nr_amp_terms + p * nr_phase_terms + m) *
                  phase_basis(m, k, l, 0);
            }
            phase(i, p, j, k, l) = (float)product;
          }
        }
      }
    }
  }
}

void do_calc_aterms(
    const int nr_channel_blocks, const int nr_phase_updates,
    const int subgrid_size, const int nr_antennas, const int nr_terms,
    const int nr_amp_terms, const int nr_phase_terms,
    aocommon::xt::Span<float, 5>& aterm_amp_x,
    aocommon::xt::Span<float, 5>& aterm_amp_y,
    aocommon::xt::Span<float, 5>& aterm_phase_x,
    aocommon::xt::Span<float, 5>& aterm_phase_y,
    aocommon::xt::Span<float, 5>& phase,
    aocommon::xt::Span<std::complex<float>, 5>& aterm_exp_x,
    aocommon::xt::Span<std::complex<float>, 5>& aterm_exp_y,
    aocommon::xt::Span<idg::Matrix2x2<std::complex<float>>, 5>& aterm) {
  /*
   * sizes of aterm_amp_{x|y}, aterm_phase_{x|y}, phase :
   * nr_channel_blocks x nr_phase_updates x nr_antennas x subgrid_size x
   subgrid_size

   * size of aterm_exp_{x|y} :
      nr_channel_blocks x nr_phase_updates x nr_antennas x subgrid_size x
   subgrid_size
   * size of aterm (2x2 mat):
      nr_channel_blocks x nr_phase_updates x nr_antennas x subgrid_size x
   subgrid_size
   */

  for (size_t i = 0; i < (size_t)nr_channel_blocks; i++) {
    for (size_t p = 0; p < (size_t)nr_phase_updates; p++) {
#pragma omp parallel for collapse(2)
      for (size_t j = 0; j < (size_t)nr_antennas; j++) {
        for (size_t k = 0; k < (size_t)subgrid_size; k++) {
          float sinval_x[subgrid_size];
          float cosval_x[subgrid_size];
          float phaseval_x[subgrid_size];
          float sinval_y[subgrid_size];
          float cosval_y[subgrid_size];
          float phaseval_y[subgrid_size];

          float ampval_x[subgrid_size];
          float ampval_y[subgrid_size];
#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            phaseval_x[l] = phase(i, p, j, k, l) + aterm_phase_x(i, p, j, k, l);
            phaseval_y[l] = phase(i, p, j, k, l) + aterm_phase_y(i, p, j, k, l);
            ampval_x[l] = aterm_amp_x(i, p, j, k, l);
            ampval_y[l] = aterm_amp_y(i, p, j, k, l);
          }
#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            sinval_x[l] = sinf(phaseval_x[l]);
          }
#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            cosval_x[l] = cosf(phaseval_x[l]);
          }
#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            sinval_y[l] = sinf(phaseval_y[l]);
          }
#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            cosval_y[l] = cosf(phaseval_y[l]);
          }

#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            aterm_exp_x(i, p, j, k, l) = {cosval_x[l], sinval_x[l]};
            aterm_exp_y(i, p, j, k, l) = {cosval_y[l], sinval_y[l]};
          }

#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            sinval_x[l] *= ampval_x[l];
            cosval_x[l] *= ampval_x[l];
          }
#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            sinval_y[l] *= ampval_y[l];
            cosval_y[l] *= ampval_y[l];
          }

#pragma GCC ivdep
          for (size_t l = 0; l < (size_t)subgrid_size; l++) {
            idg::Matrix2x2<std::complex<float>>& mat = aterm(i, p, j, k, l);
            // xy and yx are already set to zero
            mat.xx = {cosval_x[l], sinval_x[l]};
            mat.yy = {cosval_y[l], sinval_y[l]};
          }
        }
      }
    }
  }
}

void do_calc_aterm_derivatives(
    const int nr_channel_blocks, const int nr_phase_updates,
    const int subgrid_size, const int antenna_nr, const int nr_terms,
    const int nr_amp_terms, const int nr_phase_terms,
    aocommon::xt::Span<double, 3>& parameters,
    const aocommon::xt::Span<double, 4>& amp_basis1,
    const aocommon::xt::Span<double, 4>& amp_basis2,
    const aocommon::xt::Span<double, 4>& slow_phase_basis1,
    const aocommon::xt::Span<double, 4>& slow_phase_basis2,
    const aocommon::xt::Span<double, 4>& phase_basis,
    aocommon::xt::Span<std::complex<float>, 5>& aterm_exp_x,
    aocommon::xt::Span<std::complex<float>, 5>& aterm_exp_y,
    aocommon::xt::Span<idg::Matrix2x2<std::complex<float>>, 5>& aterm,
    aocommon::xt::Span<idg::Matrix2x2<std::complex<float>>, 5>& aterm_deriv) {
  for (size_t i = 0; i < (size_t)nr_channel_blocks; i++) {
    for (size_t p = 0; p < (size_t)nr_phase_updates; p++) {
#pragma omp parallel for collapse(2)
      for (size_t k = 0; k < (size_t)subgrid_size; k++) {
        for (size_t l = 0; l < (size_t)subgrid_size; l++) {
          idg::Matrix2x2<std::complex<float>>& full_mat =
              aterm(i, p, antenna_nr, k, l);
          std::complex<float>& exp_x = aterm_exp_x(i, p, antenna_nr, k, l);
          std::complex<float>& exp_y = aterm_exp_y(i, p, antenna_nr, k, l);

#pragma GCC ivdep
          for (size_t m = 0; m < (size_t)nr_amp_terms; m++) {
            idg::Matrix2x2<std::complex<float>>& deriv_mat =
                aterm_deriv(i, p, m, k, l);
            float basis = (float)amp_basis1(m, k, l, 0);
            float xx_re = exp_x.real() * basis;
            float xx_im = exp_x.imag() * basis;
            deriv_mat.xx = {xx_re, xx_im};
          }
#pragma GCC ivdep
          for (size_t m = 0; m < (size_t)nr_amp_terms; m++) {
            idg::Matrix2x2<std::complex<float>>& deriv_mat =
                aterm_deriv(i, p, m + nr_amp_terms, k, l);
            float basis = (float)amp_basis2(m, k, l, 3);
            float yy_re = exp_y.real() * basis;
            float yy_im = exp_y.imag() * basis;
            deriv_mat.yy = {yy_re, yy_im};
          }
#pragma GCC ivdep
          for (size_t m = 0; m < (size_t)nr_amp_terms; m++) {
            idg::Matrix2x2<std::complex<float>>& deriv_mat =
                aterm_deriv(i, p, m + 2 * nr_amp_terms, k, l);
            float basis = (float)slow_phase_basis1(m, k, l, 0);
            float xx_re = full_mat.xx.real() * basis;
            float xx_im = full_mat.xx.imag() * basis;
            deriv_mat.xx = {-xx_im, xx_re};
          }
#pragma GCC ivdep
          for (size_t m = 0; m < (size_t)nr_amp_terms; m++) {
            idg::Matrix2x2<std::complex<float>>& deriv_mat =
                aterm_deriv(i, p, m + 3 * nr_amp_terms, k, l);
            float basis = (float)slow_phase_basis2(m, k, l, 3);
            float yy_re = full_mat.yy.real() * basis;
            float yy_im = full_mat.yy.imag() * basis;
            deriv_mat.yy = {-yy_im, yy_re};
          }

#pragma GCC ivdep
          for (size_t m = 0; m < (size_t)nr_phase_terms; m++) {
            idg::Matrix2x2<std::complex<float>>& deriv_mat =
                aterm_deriv(i, p, m + 4 * nr_amp_terms, k, l);
            // scalar basis, to multiply phase_mat with a (scalar x j)
            float basis = (float)phase_basis(m, k, l, 0);
            float xx_re = full_mat.xx.real() * basis;
            float xx_im = full_mat.xx.imag() * basis;
            float yy_re = full_mat.yy.real() * basis;
            float yy_im = full_mat.yy.imag() * basis;
            deriv_mat.xx = {-xx_im, xx_re};
            deriv_mat.yy = {-yy_im, yy_re};
          }
        }
      }
    }
  }
}

double lbfgs_rapthor_cost_function(double* unknowns, int n_unknowns,
                                   void* extra_data) {
  assert(extra_data);
  const lbfgs_idgcal_rapthor_data* lt =
      reinterpret_cast<lbfgs_idgcal_rapthor_data*>(extra_data);
  const persistent_data_t* lbfgs_persist_data = lt->ptdata;
  unsigned start_subgrid = 0;
  unsigned offset_subgrid = 1;
  if (lbfgs_persist_data) {
    start_subgrid = lbfgs_persist_data->offset;
    offset_subgrid = lbfgs_persist_data->nlen;
  }
  const size_t nr_phase_updates = lt->nr_timeslots;
  const size_t nr_terms =
      4 * lt->nr_amp_terms + lt->nr_phase_terms * nr_phase_updates;
  const std::array<size_t, 3> parameters_shape{
      static_cast<size_t>(lt->nr_channel_blocks),
      static_cast<size_t>(lt->nr_antennas), static_cast<size_t>(nr_terms)};

  aocommon::xt::Span<double, 3> parameters =
      aocommon::xt::CreateSpan(unknowns, parameters_shape);
  // TODO project parameters
  if (lt->antenna_constraint.shape(0)) {
    for (int channel_block = 0; channel_block < lt->nr_channel_blocks;
         channel_block++) {
      for (int i = 4 * lt->nr_amp_terms; i < nr_terms; i++) {
        xt::view(parameters, channel_block, xt::all(), i, xt::newaxis()) =
            xt::linalg::dot(
                lt->antenna_constraint,
                xt::eval(xt::view(parameters, channel_block, xt::all(), i)));
      }
    }
  }

  do_calc_amp_phase(
      lt->nr_channel_blocks, nr_phase_updates, lt->subgrid_size,
      lt->nr_antennas, nr_terms, lt->nr_amp_terms, lt->nr_phase_terms,
      parameters, lt->amp_basis1, lt->amp_basis2, lt->slow_phase_basis1,
      lt->slow_phase_basis2, lt->phase_basis, lt->aterm_amp_x, lt->aterm_amp_y,
      lt->aterm_phase_x, lt->aterm_phase_y, lt->phase);

  do_calc_aterms(lt->nr_channel_blocks, nr_phase_updates, lt->subgrid_size,
                 lt->nr_antennas, nr_terms, lt->nr_amp_terms,
                 lt->nr_phase_terms, lt->aterm_amp_x, lt->aterm_amp_y,
                 lt->aterm_phase_x, lt->aterm_phase_y, lt->phase,
                 lt->aterm_exp_x, lt->aterm_exp_y, lt->aterm);

  double total_residual = 0.0;
  double residual;

  const std::array<size_t, 1> residual_shape{1};
  auto residual_span = aocommon::xt::CreateSpan(&residual, residual_shape);

  for (size_t antenna_nr = 0; antenna_nr < lt->nr_antennas; antenna_nr++) {
    residual = 0.0;

    lt->proxy->calibrate_update_cost(antenna_nr, start_subgrid, offset_subgrid,
                                     lt->aterm, residual_span);

    total_residual += residual;
  }
  return total_residual;
}

void lbfgs_rapthor_grad_function(double* unknowns, double* gradient,
                                 int n_unknowns, void* extra_data) {
  assert(extra_data);
  const lbfgs_idgcal_rapthor_data* lt =
      reinterpret_cast<lbfgs_idgcal_rapthor_data*>(extra_data);
  const persistent_data_t* lbfgs_persist_data = lt->ptdata;
  unsigned start_subgrid = 0;
  unsigned offset_subgrid = 1;
  if (lbfgs_persist_data) {
    start_subgrid = lbfgs_persist_data->offset;
    offset_subgrid = lbfgs_persist_data->nlen;
  }
  const size_t nr_phase_updates = lt->nr_timeslots;
  const size_t nr_terms =
      4 * lt->nr_amp_terms + lt->nr_phase_terms * nr_phase_updates;

  const size_t nr_local_terms = 4 * lt->nr_amp_terms + lt->nr_phase_terms;

  const std::array<size_t, 3> parameters_shape{
      static_cast<size_t>(lt->nr_channel_blocks),
      static_cast<size_t>(lt->nr_antennas), static_cast<size_t>(nr_terms)};

  aocommon::xt::Span<double, 3> parameters =
      aocommon::xt::CreateSpan(unknowns, parameters_shape);
  // TODO: project parameters
  if (lt->antenna_constraint.shape(0)) {
    for (int channel_block = 0; channel_block < lt->nr_channel_blocks;
         channel_block++) {
      for (int i = 4 * lt->nr_amp_terms; i < nr_terms; i++) {
        xt::view(parameters, channel_block, xt::all(), i, xt::newaxis()) =
            xt::linalg::dot(
                lt->antenna_constraint,
                xt::eval(xt::view(parameters, channel_block, xt::all(), i)));
      }
    }
  }

  aocommon::xt::Span<double, 3> global_gradient =
      aocommon::xt::CreateSpan(gradient, parameters_shape);

  do_calc_amp_phase(
      lt->nr_channel_blocks, nr_phase_updates, lt->subgrid_size,
      lt->nr_antennas, nr_terms, lt->nr_amp_terms, lt->nr_phase_terms,
      parameters, lt->amp_basis1, lt->amp_basis2, lt->slow_phase_basis1,
      lt->slow_phase_basis2, lt->phase_basis, lt->aterm_amp_x, lt->aterm_amp_y,
      lt->aterm_phase_x, lt->aterm_phase_y, lt->phase);

  do_calc_aterms(lt->nr_channel_blocks, nr_phase_updates, lt->subgrid_size,
                 lt->nr_antennas, nr_terms, lt->nr_amp_terms,
                 lt->nr_phase_terms, lt->aterm_amp_x, lt->aterm_amp_y,
                 lt->aterm_phase_x, lt->aterm_phase_y, lt->phase,
                 lt->aterm_exp_x, lt->aterm_exp_y, lt->aterm);

  const std::complex<float>* aterm_ptr =
      reinterpret_cast<const std::complex<float>*>(lt->aterm.data());
  const std::complex<float>* aterm_derivative_ptr =
      reinterpret_cast<const std::complex<float>*>(lt->aterm_deriv.data());

  double total_residual = 0.0;
  double residual;

  const std::array<size_t, 1> residual_shape{1};
  auto residual_span = aocommon::xt::CreateSpan(&residual, residual_shape);

  for (size_t antenna_nr = 0; antenna_nr < lt->nr_antennas; antenna_nr++) {
    // Update aterm_deriv for this antenna
    memset(static_cast<void*>(lt->aterm_deriv.data()), 0,
           sizeof(std::complex<float>) * lt->nr_channel_blocks *
               nr_phase_updates * nr_local_terms * lt->subgrid_size *
               lt->subgrid_size * 4);

    do_calc_aterm_derivatives(
        lt->nr_channel_blocks, nr_phase_updates, lt->subgrid_size, antenna_nr,
        nr_terms, lt->nr_amp_terms, lt->nr_phase_terms, parameters,
        lt->amp_basis1, lt->amp_basis2, lt->slow_phase_basis1,
        lt->slow_phase_basis2, lt->phase_basis, lt->aterm_exp_x,
        lt->aterm_exp_y, lt->aterm, lt->aterm_deriv);

    double* local_gradient_ptr = lt->local_gradient.data();
    memset(static_cast<void*>(local_gradient_ptr), 0,
           sizeof(double) * lt->nr_channel_blocks * nr_phase_updates *
               nr_local_terms);

    lt->proxy->calibrate_update_gradient(
        antenna_nr, start_subgrid, offset_subgrid, lt->aterm, lt->aterm_deriv,
        lt->local_gradient, residual_span);

    // global gradient shape : lt->nr_channel_blocks x lt->nr_antennas x
    // lt->nr_terms, and local gradient shape : lt->nr_channel_blocks x
    // lt->nr_timeslots(=nr_phase_updates) x lt->nr_terms
    for (size_t i = 0; i < lt->nr_channel_blocks; i++) {
      for (size_t j = 0; j < lt->nr_amp_terms * 4; j++) {
        double gsum = 0.0;
        for (size_t k = 0; k < nr_phase_updates; k++) {
          gsum += lt->local_gradient(i, k, j);
        }
        global_gradient(i, antenna_nr, j) = -2.0 * gsum;
      }
      for (size_t k = 0; k < nr_phase_updates; k++) {
        for (size_t j = 0; j < lt->nr_phase_terms; j++) {
          global_gradient(i, antenna_nr,
                          lt->nr_amp_terms * 4 + k * lt->nr_phase_terms + j) =
              -2.0 * lt->local_gradient(i, k, j + lt->nr_amp_terms * 4);
          // Note the -2.0 scaling, which ideally should be done within the
          // kernels
        }
      }
    }
  }
  // TODO project global_gradient
  if (lt->antenna_constraint.shape(0)) {
    for (int channel_block = 0; channel_block < lt->nr_channel_blocks;
         channel_block++) {
      for (int i = 4 * lt->nr_amp_terms; i < nr_terms; i++) {
        xt::view(global_gradient, channel_block, xt::all(), i, xt::newaxis()) =
            xt::linalg::dot(lt->antenna_constraint,
                            xt::eval(xt::view(global_gradient, channel_block,
                                              xt::all(), i)));
      }
    }
  }
}

double lbfgs_fit_rapthor(py::object& p, xt::pytensor<double, 3>& parameters,
                         xt::pytensor<double, 3>& parameters_lower_bound,
                         xt::pytensor<double, 3>& parameters_upper_bound,
                         xt::pytensor<double, 4>& amp_basis1,
                         xt::pytensor<double, 4>& amp_basis2,
                         xt::pytensor<double, 4>& slow_phase_basis1,
                         xt::pytensor<double, 4>& slow_phase_basis2,
                         xt::pytensor<double, 4>& phase_basis,
                         xt::pytensor<double, 2>& antenna_constraint,
                         const int lbfgs_max_iterations,
                         const int lbfgs_history_size,
                         const int lbfgs_minibatch_size, const int lbfgs_epochs,
                         const int nr_channels) {
  idg::proxy::Proxy* proxy = reinterpret_cast<idg::proxy::Proxy*>(
      py::object(p.attr("obj")).cast<size_t>());

  xt::xtensor<double, 3> parameters_xtensor(parameters);
  aocommon::xt::Span<double, 3> parameters_span =
      aocommon::xt::CreateSpan(parameters_xtensor);

  const int nr_channel_blocks = parameters.shape(0);
  const int nr_antennas = parameters.shape(1);
  const int nr_parameters = parameters.shape(2);

  xt::xtensor<double, 3> parameters_lower_bound_xtensor(parameters_lower_bound);
  aocommon::xt::Span<double, 3> parameters_lower_bound_span =
      aocommon::xt::CreateSpan(parameters_lower_bound_xtensor);

  xt::xtensor<double, 3> parameters_upper_bound_xtensor(parameters_upper_bound);
  aocommon::xt::Span<double, 3> parameters_upper_bound_span =
      aocommon::xt::CreateSpan(parameters_upper_bound_xtensor);

  xt::xtensor<double, 4> amp_basis1_xtensor(amp_basis1);
  aocommon::xt::Span<double, 4> amp_basis1_span =
      aocommon::xt::CreateSpan(amp_basis1_xtensor);

  xt::xtensor<double, 4> amp_basis2_xtensor(amp_basis2);
  aocommon::xt::Span<double, 4> amp_basis2_span =
      aocommon::xt::CreateSpan(amp_basis2_xtensor);

  xt::xtensor<double, 4> slow_phase_basis1_xtensor(slow_phase_basis1);
  aocommon::xt::Span<double, 4> slow_phase_basis1_span =
      aocommon::xt::CreateSpan(slow_phase_basis1_xtensor);

  xt::xtensor<double, 4> slow_phase_basis2_xtensor(slow_phase_basis2);
  aocommon::xt::Span<double, 4> slow_phase_basis2_span =
      aocommon::xt::CreateSpan(slow_phase_basis2_xtensor);

  xt::xtensor<double, 4> phase_basis_xtensor(phase_basis);
  aocommon::xt::Span<double, 4> phase_basis_span =
      aocommon::xt::CreateSpan(phase_basis_xtensor);

  xt::xtensor<double, 2> antenna_constraint_xtensor(antenna_constraint);
  aocommon::xt::Span<double, 2> antenna_constraint_span =
      aocommon::xt::CreateSpan(antenna_constraint_xtensor);

  const int nr_amp_terms = amp_basis1_span.shape(0);
  const int subgrid_size = amp_basis1_span.shape(1);
  const int nr_phase_terms = phase_basis_span.shape(0);
  const int nr_correlations = 4;

  const int nr_phase_updates =
      (nr_parameters - 4 * nr_amp_terms) / nr_phase_terms;

  const int nr_local_parameters = 4 * nr_amp_terms + nr_phase_terms;

  double residual{0.0};

  idg::Tensor<float, 5> aterm_amp_x = proxy->allocate_tensor<float, 5>(
      {(size_t)nr_channel_blocks, (size_t)nr_phase_updates, (size_t)nr_antennas,
       (size_t)subgrid_size, (size_t)subgrid_size});
  idg::Tensor<float, 5> aterm_amp_y = proxy->allocate_tensor<float, 5>(
      {(size_t)nr_channel_blocks, (size_t)nr_phase_updates, (size_t)nr_antennas,
       (size_t)subgrid_size, (size_t)subgrid_size});
  idg::Tensor<float, 5> aterm_phase_x = proxy->allocate_tensor<float, 5>(
      {(size_t)nr_channel_blocks, (size_t)nr_phase_updates, (size_t)nr_antennas,
       (size_t)subgrid_size, (size_t)subgrid_size});
  idg::Tensor<float, 5> aterm_phase_y = proxy->allocate_tensor<float, 5>(
      {(size_t)nr_channel_blocks, (size_t)nr_phase_updates, (size_t)nr_antennas,
       (size_t)subgrid_size, (size_t)subgrid_size});
  idg::Tensor<std::complex<float>, 5> aterm_exp_x =
      proxy->allocate_tensor<std::complex<float>, 5>(
          {(size_t)nr_channel_blocks, (size_t)nr_phase_updates,
           (size_t)nr_antennas, (size_t)subgrid_size, (size_t)subgrid_size});
  idg::Tensor<std::complex<float>, 5> aterm_exp_y =
      proxy->allocate_tensor<std::complex<float>, 5>(
          {(size_t)nr_channel_blocks, (size_t)nr_phase_updates,
           (size_t)nr_antennas, (size_t)subgrid_size, (size_t)subgrid_size});
  idg::Tensor<float, 5> phase = proxy->allocate_tensor<float, 5>(
      {(size_t)nr_channel_blocks, (size_t)nr_phase_updates, (size_t)nr_antennas,
       (size_t)subgrid_size, (size_t)subgrid_size});

  // Create aterms (per station) and aterms_deriv
  idg::Tensor<idg::Matrix2x2<std::complex<float>>, 5> aterm =
      proxy->allocate_tensor<idg::Matrix2x2<std::complex<float>>, 5>(
          {(size_t)nr_channel_blocks, (size_t)nr_phase_updates,
           (size_t)nr_antennas, (size_t)subgrid_size, (size_t)subgrid_size});
  memset(static_cast<void*>(aterm.Span().data()), 0,
         sizeof(std::complex<float>) * nr_channel_blocks * nr_phase_updates *
             nr_antennas * subgrid_size * subgrid_size * 4);

  // antenna dim is dropped
  idg::Tensor<idg::Matrix2x2<std::complex<float>>, 5> aterm_deriv =
      proxy->allocate_tensor<idg::Matrix2x2<std::complex<float>>, 5>(
          {(size_t)nr_channel_blocks, (size_t)nr_phase_updates,
           (size_t)nr_local_parameters, (size_t)subgrid_size,
           (size_t)subgrid_size});

  // gradient storage
  idg::Tensor<double, 3> local_gradient = proxy->allocate_tensor<double, 3>(
      {(size_t)nr_channel_blocks, (size_t)nr_phase_updates,
       (size_t)nr_local_parameters});

  lbfgs_idgcal_rapthor_data lbfgs_dat{proxy,
                                      amp_basis1_span,
                                      amp_basis2_span,
                                      slow_phase_basis1_span,
                                      slow_phase_basis2_span,
                                      phase_basis_span,
                                      antenna_constraint_span,
                                      aterm_amp_x.Span(),
                                      aterm_amp_y.Span(),
                                      aterm_phase_x.Span(),
                                      aterm_phase_y.Span(),
                                      aterm_exp_x.Span(),
                                      aterm_exp_y.Span(),
                                      aterm.Span(),
                                      aterm_deriv.Span(),
                                      phase.Span(),
                                      local_gradient.Span(),
                                      nr_correlations,
                                      (size_t)nr_channels,
                                      (size_t)nr_channel_blocks,
                                      (size_t)subgrid_size,
                                      (size_t)nr_antennas,
                                      (size_t)nr_phase_updates,
                                      (size_t)nr_amp_terms,
                                      (size_t)nr_phase_terms,
                                      (size_t)nr_correlations};

  int n_solutions = parameters.size();

  // Decide to use stochastic mode depending on minibatch size
  // and total number of subgrids
  int minibatch_mode = ((subgrid_size > 1) && (lbfgs_minibatch_size > 1));
  persistent_data_t lbfgs_persist_data;
  if (minibatch_mode) {
    assert(lbfgs_minibatch_size <= subgrid_size * subgrid_size);
    // Note: minibatches divide 'nr_subgrids' into 'minibatches'
    // Each minibatch will work on subgrids indexed as:
    // offset, offset+minibatch_size, offset+2*minibatch_size, ..., <=
    // last_subgrid Not last_subgrid is different for each baseline
    lbfgsb_persist_init(&lbfgs_persist_data, lbfgs_minibatch_size, n_solutions,
                        nr_channels / nr_channel_blocks, lbfgs_history_size, 1);
    lbfgs_dat.ptdata = &lbfgs_persist_data;
  } else {
    lbfgs_dat.ptdata = nullptr;
  }

  if (!minibatch_mode) {
    lbfgsb_fit(lbfgs_rapthor_cost_function, lbfgs_rapthor_grad_function,
               parameters.data(), parameters_lower_bound.data(),
               parameters_upper_bound.data(), n_solutions, lbfgs_max_iterations,
               lbfgs_history_size, (void*)&lbfgs_dat, nullptr);
  } else {
    int random_offset = std::rand() % lbfgs_minibatch_size;
    for (int epoch = 0; epoch < lbfgs_epochs; epoch++) {
      for (int batch = 0; batch < lbfgs_minibatch_size; batch++) {
        lbfgs_persist_data.offset = (batch + random_offset) %
                                    lbfgs_minibatch_size;  // add random offset
        lbfgs_persist_data.nlen = lbfgs_minibatch_size;
        lbfgsb_fit(lbfgs_rapthor_cost_function, lbfgs_rapthor_grad_function,
                   parameters.data(), parameters_lower_bound.data(),
                   parameters_upper_bound.data(), n_solutions,
                   lbfgs_max_iterations, lbfgs_history_size, (void*)&lbfgs_dat,
                   &lbfgs_persist_data);
      }
    }

    // Reset minibatches to full for evaluating final iterations and residual
    // to cover the full subgrids, we start from 0 and increment by 1
    lbfgs_persist_data.offset = 0;
    lbfgs_persist_data.nlen = 1;
    lbfgsb_fit(lbfgs_rapthor_cost_function, lbfgs_rapthor_grad_function,
               parameters.data(), parameters_lower_bound.data(),
               parameters_upper_bound.data(), n_solutions, lbfgs_max_iterations,
               lbfgs_history_size, (void*)&lbfgs_dat, &lbfgs_persist_data);
  }

  // TODO project parameters
  if (antenna_constraint.shape(0)) {
    const size_t nr_terms =
        4 * nr_amp_terms + nr_phase_terms * nr_phase_updates;
    for (int channel_block = 0; channel_block < nr_channel_blocks;
         channel_block++) {
      for (int i = 4 * nr_amp_terms; i < nr_terms; i++) {
        xt::view(parameters, channel_block, xt::all(), i, xt::newaxis()) =
            xt::linalg::dot(
                antenna_constraint,
                xt::eval(xt::view(parameters, channel_block, xt::all(), i)));
      }
    }
  }

  // calculate residual
  residual = lbfgs_rapthor_cost_function(parameters.data(), n_solutions,
                                         (void*)&lbfgs_dat);

  if (minibatch_mode) {
    lbfgsb_persist_clear(&lbfgs_persist_data);
  }

  return residual;
}

bool fit(py::object p) {
  idg::proxy::Proxy* proxy = reinterpret_cast<idg::proxy::Proxy*>(
      py::object(p.attr("obj")).cast<size_t>());
  return proxy->supports_wtiling();
}

PYBIND11_MODULE(calibration, m) {
  xt::import_numpy();
  m.doc() = R"pbdoc(
   calibration
  )pbdoc";

  m.def("lbfgs_fit_rapthor", lbfgs_fit_rapthor);
}
