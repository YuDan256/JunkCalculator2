#include "SymMatrix.h"
#include "Groebner.h"
#include "Integration.h"
#include "../math/Matrix.h" // 借用 kMaxPrintMatrixDim
#include <sstream>
#include <algorithm>

namespace jc {

    // ==========================================
    // 构造函数与基础访问
    // ==========================================
    SymMatrix::SymMatrix(int r, int c) : rows(r), cols(c), data(r * c, SymExpr(BigInt(0))) {}

    SymMatrix::SymMatrix(int r, int c, const std::vector<SymExpr>& flat_data)
        : rows(r), cols(c), data(flat_data) {
        if (flat_data.size() != static_cast<size_t>(r * c)) {
            JC2_THROW(ValueError, "Data size does not match dimensions.");
        }
    }

    SymMatrix::SymMatrix(const SymExpr& num) : rows(1), cols(1), data(1, num) {}
    SymMatrix::SymMatrix() : rows(0), cols(0), data() {}

    SymExpr& SymMatrix::operator()(int row, int col) {
        if (row >= 0 && row < rows && col >= 0 && col < cols) return data[static_cast<size_t>(col) * rows + row];
        JC2_THROW(ValueError, "Index (" + std::to_string(row) + ", " + std::to_string(col) + ") out of bounds (" + std::to_string(rows) + "x" + std::to_string(cols) + ").");
    }

    const SymExpr& SymMatrix::operator()(int row, int col) const {
        if (row >= 0 && row < rows && col >= 0 && col < cols) return data[static_cast<size_t>(col) * rows + row];
        JC2_THROW(ValueError, "Index (" + std::to_string(row) + ", " + std::to_string(col) + ") out of bounds (" + std::to_string(rows) + "x" + std::to_string(cols) + ").");
    }

    SymMatrix SymMatrix::view(int rStart, int rStep, int rCount, int cStart, int cStep, int cCount) const {
        SymMatrix result(rCount, cCount);
        for (int i = 0; i < rCount; ++i)
            for (int j = 0; j < cCount; ++j)
                result(i, j) = (*this)(rStart + i * rStep, cStart + j * cStep);
        return result;
    }

    // ==========================================
    // 零等价探测器 (Zero Equivalence)
    // ==========================================
    bool SymMatrix::isSymZero(const SymExpr& expr) {
        if (!expr.ptr) return true;
        if (expr.isZero()) return true;
        
        // 浅层探测失败，使用轻量级展开化简进行零等价判定，避免调用极度耗时的 full_simplify
        try {
            SymExpr simplified = simplifyCore(expand_core(expr, SymConfig::maxExpandTerms));
            return simplified.isZero();
        } catch (...) {
            // 如果化简过程抛出异常（如超时或中断），保守返回 false
            return false;
        }
    }

    // ==========================================
    // 基础算术
    // ==========================================
    SymMatrix SymMatrix::operator+(const SymMatrix& other) const {
        if (isScalar() && other.isScalar()) return SymMatrix(data[0] + other.data[0]);
        if (rows != other.rows || cols != other.cols) JC2_THROW(ValueError, "Dimensions mismatch (+): " + std::to_string(rows) + "x" + std::to_string(cols) + " vs " + std::to_string(other.rows) + "x" + std::to_string(other.cols) + ".");

        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = data[i] + other.data[i];
        }
        return result;
    }

    SymMatrix SymMatrix::operator-(const SymMatrix& other) const {
        if (isScalar() && other.isScalar()) return SymMatrix(data[0] - other.data[0]);
        if (rows != other.rows || cols != other.cols) JC2_THROW(ValueError, "Dimensions mismatch (-): " + std::to_string(rows) + "x" + std::to_string(cols) + " vs " + std::to_string(other.rows) + "x" + std::to_string(other.cols) + ".");

        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = data[i] - other.data[i];
        }
        return result;
    }

    SymMatrix SymMatrix::operator-() const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = -data[i];
        }
        return result;
    }

    SymMatrix SymMatrix::operator*(const SymExpr& scalar) const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = data[i] * scalar;
        }
        return result;
    }

    SymMatrix operator*(const SymExpr& scalar, const SymMatrix& rhs) {
        return rhs * scalar;
    }

    SymMatrix SymMatrix::operator/(const SymExpr& scalar) const {
        if (isSymZero(scalar)) JC2_THROW(SymbolicError, "Division by zero.");
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = data[i] / scalar;
        }
        return result;
    }

    // ==========================================
    // 矩阵乘法 (带防膨胀机制)
    // ==========================================
    SymMatrix SymMatrix::operator*(const SymMatrix& other) const {
        if (cols != other.rows) JC2_THROW(ValueError, "Cols must equal rows (*): " + std::to_string(cols) + " vs " + std::to_string(other.rows) + ".");

        SymMatrix result(rows, other.cols);
        std::vector<std::vector<SymNode*>> cellTerms(rows * other.cols);
        
        for (int i = 0; i < rows; ++i) {
            checkInterrupt();
            for (int k = 0; k < cols; ++k) {
                SymExpr r = (*this)(i, k);
                if (isSymZero(r)) continue; // 稀疏跳跃
                
                for (int j = 0; j < other.cols; ++j) {
                    SymExpr c = other(k, j);
                    if (isSymZero(c)) continue;
                    SymExpr term = r * c;
                    if (!term.isZero()) {
                        cellTerms[i * other.cols + j].push_back(term.ptr);
                    }
                }
            }
        }
        
        for (int i = 0; i < rows; ++i) {
            for (int j = 0; j < other.cols; ++j) {
                auto& terms = cellTerms[i * other.cols + j];
                if (terms.empty()) {
                    result(i, j) = SymExpr(BigInt(0));
                } else if (terms.size() == 1) {
                    result(i, j) = jc::simplify(expand_core(SymExpr(terms[0]), SymConfig::maxExpandTerms));
                } else {
                    SymExpr sumExpr(new SymAdd(std::move(terms)));
                    result(i, j) = jc::simplify(expand_core(sumExpr, SymConfig::maxExpandTerms));
                }
            }
        }
        return result;
    }

    // ==========================================
    // 标量加减 (A ± c*I)
    // ==========================================
    SymMatrix SymMatrix::operator+(const SymExpr& scalar) const {
        if (rows != cols) JC2_THROW(ValueError, "Scalar addition requires square matrix.");
        SymMatrix result(*this);
        for (int i = 0; i < rows; ++i) result(i, i) = result(i, i) + scalar;
        return result;
    }

    SymMatrix operator+(const SymExpr& scalar, const SymMatrix& rhs) {
        return rhs + scalar;
    }

    SymMatrix SymMatrix::operator-(const SymExpr& scalar) const {
        if (rows != cols) JC2_THROW(ValueError, "Scalar subtraction requires square matrix.");
        SymMatrix result(*this);
        for (int i = 0; i < rows; ++i) result(i, i) = result(i, i) - scalar;
        return result;
    }

    SymMatrix operator-(const SymExpr& scalar, const SymMatrix& rhs) {
        if (rhs.getRows() != rhs.getCols()) JC2_THROW(ValueError, "Scalar subtraction requires square matrix.");
        SymMatrix result = -rhs;
        for (int i = 0; i < rhs.getRows(); ++i) result(i, i) = result(i, i) + scalar;
        return result;
    }

    // ==========================================
    // 结构操作
    // ==========================================
    SymMatrix SymMatrix::transpose() const {
        SymMatrix result(cols, rows);
        for (int i = 0; i < rows; i++) {
            for (int j = 0; j < cols; j++) {
                result(j, i) = (*this)(i, j);
            }
        }
        return result;
    }

    SymMatrix SymMatrix::subMatrix(int excludeRow, int excludeCol) const {
        if (rows <= 1 || cols <= 1) JC2_THROW(ValueError, "Matrix too small for subMatrix.");
        SymMatrix result(rows - 1, cols - 1);
        int ri = 0;
        for (int i = 0; i < rows; ++i) {
            if (i == excludeRow) continue;
            int rj = 0;
            for (int j = 0; j < cols; ++j) {
                if (j == excludeCol) continue;
                result(ri, rj) = (*this)(i, j);
                rj++;
            }
            ri++;
        }
        return result;
    }

    void SymMatrix::swapRows(int row1, int row2) {
        if (row1 < 0 || row1 >= rows || row2 < 0 || row2 >= rows) JC2_THROW(ValueError, "Row index out of bounds (row1=" + std::to_string(row1) + ", row2=" + std::to_string(row2) + ", size=" + std::to_string(rows) + ").");
        for (int j = 0; j < cols; ++j) {
            SymExpr temp = (*this)(row1, j);
            (*this)(row1, j) = (*this)(row2, j);
            (*this)(row2, j) = temp;
        }
    }

    void SymMatrix::swapCols(int col1, int col2) {
        if (col1 < 0 || col1 >= cols || col2 < 0 || col2 >= cols) JC2_THROW(ValueError, "Column index out of bounds (col1=" + std::to_string(col1) + ", col2=" + std::to_string(col2) + ", size=" + std::to_string(cols) + ").");
        for (int i = 0; i < rows; ++i) {
            SymExpr temp = (*this)(i, col1);
            (*this)(i, col1) = (*this)(i, col2);
            (*this)(i, col2) = temp;
        }
    }

    SymMatrix SymMatrix::getRow(int r) const {
        if (r < 0 || r >= rows) JC2_THROW(ValueError, "Row index " + std::to_string(r) + " out of bounds (0.." + std::to_string(rows - 1) + ").");
        SymMatrix result(1, cols);
        for (int j = 0; j < cols; ++j) result(0, j) = (*this)(r, j);
        return result;
    }

    SymMatrix SymMatrix::getCol(int c) const {
        if (c < 0 || c >= cols) JC2_THROW(ValueError, "Column index " + std::to_string(c) + " out of bounds (0.." + std::to_string(cols - 1) + ").");
        SymMatrix result(rows, 1);
        for (int i = 0; i < rows; ++i) result(i, 0) = (*this)(i, c);
        return result;
    }

    SymMatrix SymMatrix::deleteRow(int r) const {
        if (rows <= 1) JC2_THROW(ValueError, "Cannot delete row from single-row matrix.");
        if (r < 0 || r >= rows) JC2_THROW(ValueError, "Row index " + std::to_string(r) + " out of bounds (0.." + std::to_string(rows - 1) + ").");
        SymMatrix result(rows - 1, cols);
        int ri = 0;
        for (int i = 0; i < rows; ++i) {
            if (i == r) continue;
            for (int j = 0; j < cols; ++j) result(ri, j) = (*this)(i, j);
            ri++;
        }
        return result;
    }

    SymMatrix SymMatrix::deleteCol(int c) const {
        if (cols <= 1) JC2_THROW(ValueError, "Cannot delete col from single-column matrix.");
        if (c < 0 || c >= cols) JC2_THROW(ValueError, "Column index " + std::to_string(c) + " out of bounds (0.." + std::to_string(cols - 1) + ").");
        SymMatrix result(rows, cols - 1);
        for (int i = 0; i < rows; ++i) {
            int rj = 0;
            for (int j = 0; j < cols; ++j) {
                if (j == c) continue;
                result(i, rj++) = (*this)(i, j);
            }
        }
        return result;
    }

    SymMatrix SymMatrix::integR(const SymMatrix& other) const {
        if (rows != other.rows) JC2_THROW(ValueError, "Row counts must match for horizontal concatenation (" + std::to_string(rows) + " vs " + std::to_string(other.rows) + ").");
        SymMatrix result(rows, cols + other.cols);
        for (int i = 0; i < rows; ++i) {
            for (int j = 0; j < cols; ++j) result(i, j) = (*this)(i, j);
            for (int j = 0; j < other.cols; ++j) result(i, j + cols) = other(i, j);
        }
        return result;
    }

    SymMatrix SymMatrix::integC(const SymMatrix& other) const {
        if (cols != other.cols) JC2_THROW(ValueError, "Column counts must match for vertical concatenation (" + std::to_string(cols) + " vs " + std::to_string(other.cols) + ").");
        SymMatrix result(rows + other.rows, cols);
        for (int i = 0; i < rows; ++i)
            for (int j = 0; j < cols; ++j) result(i, j) = (*this)(i, j);
        for (int i = 0; i < other.rows; ++i)
            for (int j = 0; j < cols; ++j) result(i + rows, j) = other(i, j);
        return result;
    }

    SymMatrix SymMatrix::integD(const SymMatrix& other) const {
        SymMatrix result(rows + other.rows, cols + other.cols);
        for (int i = 0; i < rows; ++i)
            for (int j = 0; j < cols; ++j) result(i, j) = (*this)(i, j);
        for (int i = 0; i < other.rows; ++i)
            for (int j = 0; j < other.cols; ++j) result(i + rows, j + cols) = other(i, j);
        return result;
    }

    SymMatrix SymMatrix::reshape(int newRows, int newCols) const {
        return reshape(newRows, newCols, false);
    }

    SymMatrix SymMatrix::reshape(int newRows, int newCols, bool rowMajor) const {
        if (newRows < 0 || newCols < 0) JC2_THROW(ValueError, "reshape dimensions must be non-negative.");
        if (newRows * newCols != rows * cols) JC2_THROW(ValueError, "Element count mismatch in reshape (" + std::to_string(newRows * newCols) + " vs " + std::to_string(rows * cols) + ").");
        SymMatrix result(newRows, newCols);
        if (newRows == 0 || newCols == 0) return result;

        if (!rowMajor) {
            size_t k = 0;
            for (int j = 0; j < cols; ++j) {
                for (int i = 0; i < rows; ++i) {
                    const int rr = static_cast<int>(k % static_cast<size_t>(newRows));
                    const int cc = static_cast<int>(k / static_cast<size_t>(newRows));
                    result(rr, cc) = (*this)(i, j);
                    ++k;
                }
            }
        } else {
            size_t k = 0;
            for (int i = 0; i < rows; ++i) {
                for (int j = 0; j < cols; ++j) {
                    const int rr = static_cast<int>(k / static_cast<size_t>(newCols));
                    const int cc = static_cast<int>(k % static_cast<size_t>(newCols));
                    result(rr, cc) = (*this)(i, j);
                    ++k;
                }
            }
        }
        return result;
    }

    SymMatrix SymMatrix::flatten(bool rowMajor) const {
        return reshape(1, rows * cols, rowMajor);
    }

    SymMatrix SymMatrix::identity(int n) {
        SymMatrix I(n, n);
        for (int i = 0; i < n; ++i) I(i, i) = SymExpr(BigInt(1));
        return I;
    }

    SymMatrix SymMatrix::zeros(int r, int c) {
        return SymMatrix(r, c);
    }

    SymMatrix SymMatrix::ones(int r, int c) {
        SymMatrix result(r, c);
        for (auto& val : result.data) val = SymExpr(BigInt(1));
        return result;
    }

    // ==========================================
    // 高级线性代数
    // ==========================================
    SymExpr SymMatrix::determinant() const {
        if (rows != cols) JC2_THROW(ValueError, "Determinant requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        if (rows == 0) return SymExpr(BigInt(1));
        if (rows == 1) return (*this)(0, 0);
        if (rows == 2) return jc::simplify(expand_core((*this)(0,0)*(*this)(1,1) - (*this)(0,1)*(*this)(1,0), SymConfig::maxExpandTerms));

        MultiPoly::clearRegistry();
        int n = rows;
        std::vector<std::vector<MultiPoly>> M(n, std::vector<MultiPoly>(n));
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                M[i][j] = MultiPoly((*this)(i, j));
            }
        }

        MultiPoly prev_pivot(SymExpr(BigInt(1)));
        int sign = 1;

        // Bareiss 算法 (无分母高斯消元法) - 纯多项式环极速版
        for (int k = 0; k < n - 1; ++k) {
            checkInterrupt();
            int pivot_row = k;
            while (pivot_row < n && M[pivot_row][k].isZero()) {
                pivot_row++;
            }
            if (pivot_row == n) return SymExpr(BigInt(0));

            if (pivot_row != k) {
                std::swap(M[k], M[pivot_row]);
                sign = -sign;
            }

            MultiPoly pivot = M[k][k];
            for (int i = k + 1; i < n; ++i) {
                for (int j = k + 1; j < n; ++j) {
                    MultiPoly diff = (M[i][j] * pivot) - (M[i][k] * M[k][j]);
                    M[i][j] = diff.exactDivide(prev_pivot);
                }
            }
            prev_pivot = pivot;
        }

        SymExpr det = M[n - 1][n - 1].toSymExpr();
        if (sign == -1) det = jc::simplify(-det);
        return jc::simplify(det);
    }

    SymExpr SymMatrix::cofactor(int row, int col) const {
        return subMatrix(row, col).determinant();
    }

    SymExpr SymMatrix::algebraicCofactor(int row, int col) const {
        SymExpr cof = cofactor(row, col);
        if ((row + col) % 2 != 0) return simplifyCore(-cof);
        return cof;
    }

    SymMatrix SymMatrix::adjugate() const {
        if (rows != cols) JC2_THROW(ValueError, "Adjugate requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        if (rows == 1) {
            SymMatrix res(1, 1);
            res(0, 0) = SymExpr(BigInt(1));
            return res;
        }
        SymMatrix result(rows, cols);
        for (int i = 0; i < rows; ++i) {
            checkInterrupt();
            for (int j = 0; j < cols; ++j) {
                result(j, i) = algebraicCofactor(i, j); // 注意这里的 (j, i) 已经包含了转置
            }
        }
        return result;
    }

    SymMatrix SymMatrix::inverse() const {
        if (rows != cols) JC2_THROW(ValueError, "Inverse requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        if (rows == 0) return SymMatrix();
        if (rows == 1) {
            if (isSymZero((*this)(0, 0))) JC2_THROW(SymbolicError, "Matrix is singular and cannot be inverted.");
            SymMatrix res(1, 1);
            res(0, 0) = SymExpr(BigInt(1)) / (*this)(0, 0);
            return res;
        }
        if (rows == 2) {
            SymExpr det = jc::simplify(expand_core((*this)(0,0)*(*this)(1,1) - (*this)(0,1)*(*this)(1,0), SymConfig::maxExpandTerms));
            if (isSymZero(det)) JC2_THROW(SymbolicError, "Matrix is singular and cannot be inverted.");
            SymMatrix res(2, 2);
            res(0, 0) = jc::simplify((*this)(1, 1) / det);
            res(0, 1) = jc::simplify(-(*this)(0, 1) / det);
            res(1, 0) = jc::simplify(-(*this)(1, 0) / det);
            res(1, 1) = jc::simplify((*this)(0, 0) / det);
            return res;
        }

        MultiPoly::clearRegistry();
        int n = rows;
        std::vector<std::vector<MultiPoly>> aug(n, std::vector<MultiPoly>(2 * n));
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                aug[i][j] = MultiPoly((*this)(i, j));
            }
            aug[i][n + i] = MultiPoly(SymExpr(BigInt(1)));
        }

        MultiPoly prev_pivot(SymExpr(BigInt(1)));

        // Bareiss 算法 (无分母高斯-若尔当消元法) - 纯多项式环极速版
        for (int k = 0; k < n; ++k) {
            checkInterrupt();
            int pivot_row = k;
            while (pivot_row < n && aug[pivot_row][k].isZero()) {
                pivot_row++;
            }
            if (pivot_row == n) JC2_THROW(SymbolicError, "Matrix is singular and cannot be inverted.");

            if (pivot_row != k) {
                std::swap(aug[k], aug[pivot_row]);
            }

            MultiPoly pivot = aug[k][k];
            for (int i = 0; i < n; ++i) {
                if (i == k) continue;
                for (int j = k + 1; j < 2 * n; ++j) {
                    MultiPoly diff = (aug[i][j] * pivot) - (aug[i][k] * aug[k][j]);
                    aug[i][j] = diff.exactDivide(prev_pivot);
                }
            }
            prev_pivot = pivot;
        }

        SymExpr det_equiv = aug[n - 1][n - 1].toSymExpr();

        SymMatrix res(n, n);
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < n; ++j) {
                res(i, j) = jc::simplify(aug[i][n + j].toSymExpr() / det_equiv);
            }
        }
        return res;
    }

    SymMatrix SymMatrix::power(int n) const {
        if (rows != cols) JC2_THROW(ValueError, "Matrix power requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        if (n == 0) return identity(rows);
        SymMatrix base = (n > 0) ? *this : inverse();
        int exp = std::abs(n);
        SymMatrix result = identity(rows);
        while (exp > 0) {
            checkInterrupt();
            if (exp & 1) result = result * base;
            base = base * base;
            exp >>= 1;
        }
        return result;
    }

    SymExpr SymMatrix::trace() const {
        if (rows != cols) JC2_THROW(ValueError, "Trace requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        SymExpr result(BigInt(0));
        for (int i = 0; i < rows; ++i) {
            result = result + (*this)(i, i);
        }
        return jc::simplify(result);
    }

    SymExpr SymMatrix::sum() const {
        SymExpr result(BigInt(0));
        for (const auto& val : data) result = result + val;
        return jc::simplify(result);
    }

    SymExpr SymMatrix::product() const {
        SymExpr result(BigInt(1));
        for (const auto& val : data) result = result * val;
        return jc::simplify(result);
    }

    SymMatrix SymMatrix::conjugateTranspose() const {
        return transpose();
    }

    SymMatrix SymMatrix::nullSpace() const {
        if (rows == 0 || cols == 0) return SymMatrix(cols, 0);
        
        int n = rows;
        int m = cols;
        MultiPoly::clearRegistry();
        std::vector<std::vector<MultiPoly>> M(n, std::vector<MultiPoly>(m));
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < m; ++j) {
                M[i][j] = MultiPoly((*this)(i, j));
            }
        }

        MultiPoly prev_pivot(SymExpr(BigInt(1)));
        int r = 0;
        std::vector<int> pivot_cols;

        for (int k = 0; k < m && r < n; ++k) {
            checkInterrupt();
            int pivot_row = r;
            while (pivot_row < n && M[pivot_row][k].isZero()) {
                pivot_row++;
            }
            if (pivot_row == n) continue;

            if (pivot_row != r) {
                std::swap(M[r], M[pivot_row]);
            }

            pivot_cols.push_back(k);
            MultiPoly pivot = M[r][k];
            
            for (int i = 0; i < n; ++i) {
                if (i == r) continue;
                if (M[i][k].isZero()) {
                    for (int j = k + 1; j < m; ++j) {
                        MultiPoly diff = M[i][j] * pivot;
                        M[i][j] = diff.exactDivide(prev_pivot);
                    }
                } else {
                    for (int j = k + 1; j < m; ++j) {
                        MultiPoly diff = (M[i][j] * pivot) - (M[i][k] * M[r][j]);
                        M[i][j] = diff.exactDivide(prev_pivot);
                    }
                }
                M[i][k] = MultiPoly();
            }
            prev_pivot = pivot;
            r++;
        }

        int nullity = m - r;
        if (nullity == 0) return SymMatrix(m, 0);

        SymMatrix ns(m, nullity);
        int free_var_idx = 0;
        
        for (int j = 0; j < m; ++j) {
            auto it = std::find(pivot_cols.begin(), pivot_cols.end(), j);
            if (it == pivot_cols.end()) {
                ns(j, free_var_idx) = SymExpr(BigInt(1));
                for (int i = 0; i < r; ++i) {
                    int p_col = pivot_cols[i];
                    SymExpr num = jc::simplify(-M[i][j].toSymExpr());
                    SymExpr den = M[i][p_col].toSymExpr();
                    ns(p_col, free_var_idx) = jc::simplify(num / den);
                }
                free_var_idx++;
            }
        }
        return ns;
    }

    SymMatrix SymMatrix::orthogonalize() const {
        if (rows == 0 || cols == 0) return *this;
        SymMatrix res(rows, cols);
        for (int j = 0; j < cols; ++j) {
            checkInterrupt();
            SymMatrix v = getCol(j);
            SymMatrix u = v;
            for (int k = 0; k < j; ++k) {
                SymMatrix uk = res.getCol(k);
                SymExpr num = jc::simplify(expand_core((v.transpose() * uk)(0, 0), SymConfig::maxExpandTerms));
                SymExpr den = jc::simplify(expand_core((uk.transpose() * uk)(0, 0), SymConfig::maxExpandTerms));
                if (!isSymZero(den)) {
                    u = u - uk * jc::simplify(num / den);
                }
            }
            for (int i = 0; i < rows; ++i) {
                res(i, j) = jc::simplify(u(i, 0));
            }
        }
        return res;
    }

    int SymMatrix::rank() const {
        if (rows == 0 || cols == 0) return 0;
        
        int n = rows;
        int m = cols;
        MultiPoly::clearRegistry();
        std::vector<std::vector<MultiPoly>> M(n, std::vector<MultiPoly>(m));
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j < m; ++j) {
                M[i][j] = MultiPoly((*this)(i, j));
            }
        }

        MultiPoly prev_pivot(SymExpr(BigInt(1)));
        int r = 0;

        for (int k = 0; k < m && r < n; ++k) {
            checkInterrupt();
            int pivot_row = r;
            while (pivot_row < n && M[pivot_row][k].isZero()) {
                pivot_row++;
            }
            if (pivot_row == n) continue;

            if (pivot_row != r) {
                std::swap(M[r], M[pivot_row]);
            }

            MultiPoly pivot = M[r][k];
            for (int i = r + 1; i < n; ++i) {
                if (M[i][k].isZero()) {
                    for (int j = k + 1; j < m; ++j) {
                        MultiPoly diff = M[i][j] * pivot;
                        M[i][j] = diff.exactDivide(prev_pivot);
                    }
                } else {
                    for (int j = k + 1; j < m; ++j) {
                        MultiPoly diff = (M[i][j] * pivot) - (M[i][k] * M[r][j]);
                        M[i][j] = diff.exactDivide(prev_pivot);
                    }
                }
                M[i][k] = MultiPoly();
            }
            prev_pivot = pivot;
            r++;
        }

        return r;
    }

    SymExpr SymMatrix::norm() const {
        SymExpr sum(BigInt(0));
        for (const auto& val : data) {
            sum = sum + val * val;
        }
        return jc::simplify(sum ^ SymExpr(Fraction(1, 2)));
    }

    SymExpr SymMatrix::condition() const {
        if (rows != cols) JC2_THROW(ValueError, "Condition number requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        SymMatrix inv = inverse();
        return jc::simplify(norm() * inv.norm());
    }

    SymExpr SymMatrix::permanent() const {
        if (rows != cols) JC2_THROW(ValueError, "Permanent requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        int n = rows;
        if (n == 0) return SymExpr(BigInt(1));
        if (n == 1) return (*this)(0, 0);
        
        SymExpr perm(BigInt(0));
        int num_subsets = 1 << n;
        for (int s = 1; s < num_subsets; ++s) {
            checkInterrupt();
            int set_size = 0;
            for (int j = 0; j < n; ++j) {
                if (s & (1 << j)) set_size++;
            }
            
            SymExpr prod(BigInt(1));
            for (int i = 0; i < n; ++i) {
                SymExpr row_sum(BigInt(0));
                for (int j = 0; j < n; ++j) {
                    if (s & (1 << j)) {
                        row_sum = row_sum + (*this)(i, j);
                    }
                }
                prod = simplifyCore(expand_core(prod * row_sum, SymConfig::maxExpandTerms));
            }
            
            if ((n - set_size) % 2 != 0) {
                perm = jc::simplify(expand_core(perm - prod, SymConfig::maxExpandTerms));
            } else {
                perm = jc::simplify(expand_core(perm + prod, SymConfig::maxExpandTerms));
            }
        }
        return perm;
    }

    SymExpr SymMatrix::charPoly(const std::string& var) const {
        if (rows != cols) JC2_THROW(ValueError, "Characteristic polynomial requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        SymMatrix A_minus_lambdaI = *this;
        SymExpr lambda = SymExpr::makeVar(var);
        for (int i = 0; i < rows; ++i) {
            A_minus_lambdaI(i, i) = A_minus_lambdaI(i, i) - lambda;
        }
        return A_minus_lambdaI.determinant();
    }

    std::vector<SymExpr> SymMatrix::eigenvalues() const {
        if (rows != cols) JC2_THROW(ValueError, "Eigenvalues require a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        std::string lambda_var = "_lambda";
        SymExpr cp = charPoly(lambda_var);
        return solveEq(cp, lambda_var);
    }

    std::vector<std::pair<SymExpr, SymMatrix>> SymMatrix::eigenvectors() const {
        if (rows != cols) JC2_THROW(ValueError, "Eigenvectors require a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        std::vector<SymExpr> evals = eigenvalues();
        std::vector<std::pair<SymExpr, SymMatrix>> evecs;
        
        for (const auto& lambda : evals) {
            SymMatrix A_minus_lambdaI = *this;
            for (int i = 0; i < rows; ++i) {
                A_minus_lambdaI(i, i) = simplifyCore(A_minus_lambdaI(i, i) - lambda);
            }
            SymMatrix ns = A_minus_lambdaI.nullSpace();
            if (ns.getCols() > 0) {
                evecs.push_back({lambda, ns});
            }
        }
        return evecs;
    }

    SymMatrix SymMatrix::solve(const SymMatrix& b) const {
        if (rows != b.getRows()) JC2_THROW(ValueError, "Dimension mismatch in solve (" + std::to_string(rows) + " vs " + std::to_string(b.getRows()) + ").");
        if (rows == cols) {
            try {
                return inverse() * b;
            } catch (...) {
                JC2_THROW(SymbolicError, "Matrix is singular in solve.");
            }
        }
        JC2_THROW(SymbolicError, "solve for non-square matrices is not implemented yet.");
    }

    std::pair<SymMatrix, SymMatrix> SymMatrix::lu() const {
        if (rows != cols) JC2_THROW(ValueError, "LU decomposition requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        int n = rows;
        SymMatrix L = identity(n);
        SymMatrix U = *this;
        for (int i = 0; i < n; ++i) {
            checkInterrupt();
            if (isSymZero(U(i, i))) JC2_THROW(SymbolicError, "LU decomposition failed due to zero pivot.");
            for (int j = i + 1; j < n; ++j) {
                SymExpr factor = jc::simplify(U(j, i) / U(i, i));
                L(j, i) = factor;
                for (int k = i; k < n; ++k) {
                    U(j, k) = jc::simplify(U(j, k) - factor * U(i, k));
                }
            }
        }
        return {L, U};
    }

    std::pair<SymMatrix, SymMatrix> SymMatrix::qr() const {
        if (rows == 0 || cols == 0) return {*this, *this};
        SymMatrix Q(rows, cols);
        SymMatrix R = zeros(cols, cols);
        
        std::vector<SymMatrix> e_vecs;
        for (int j = 0; j < cols; ++j) {
            checkInterrupt();
            SymMatrix v = getCol(j);
            SymMatrix u = v;
            for (int k = 0; k < j; ++k) {
                SymMatrix ek = e_vecs[k];
                SymExpr r_kj = jc::simplify((ek.transpose() * v)(0, 0));
                R(k, j) = r_kj;
                u = u - ek * r_kj;
            }
            SymExpr norm_u = jc::simplify(u.norm());
            if (isSymZero(norm_u)) {
                e_vecs.push_back(u);
                R(j, j) = SymExpr(BigInt(0));
            } else {
                SymMatrix ej = u / norm_u;
                for(int r = 0; r < rows; ++r) ej(r, 0) = jc::simplify(ej(r, 0));
                e_vecs.push_back(ej);
                R(j, j) = norm_u;
            }
        }
        for (int j = 0; j < cols; ++j) {
            for (int i = 0; i < rows; ++i) {
                Q(i, j) = e_vecs[j](i, 0);
            }
        }
        return {Q, R};
    }

    std::pair<SymMatrix, SymMatrix> SymMatrix::diagonalize() const {
        if (rows != cols) JC2_THROW(ValueError, "Diagonalize requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        std::vector<std::pair<SymExpr, SymMatrix>> evecs = eigenvectors();
        
        int total_evecs = 0;
        for (const auto& pair : evecs) {
            total_evecs += pair.second.getCols();
        }
        
        if (total_evecs < rows) {
            JC2_THROW(SymbolicError, "Matrix is not diagonalizable (not enough linearly independent eigenvectors).");
        }
        
        SymMatrix P(rows, rows);
        SymMatrix D = zeros(rows, rows);
        
        int col_idx = 0;
        for (const auto& pair : evecs) {
            SymExpr lambda = pair.first;
            SymMatrix vecs = pair.second;
            for (int j = 0; j < vecs.getCols(); ++j) {
                for (int i = 0; i < rows; ++i) {
                    P(i, col_idx) = vecs(i, j);
                }
                D(col_idx, col_idx) = lambda;
                col_idx++;
            }
        }
        
        return {P, D};
    }

    SymMatrix SymMatrix::jacobian(const std::vector<std::string>& vars) const {
        int m = rows * cols;
        int n = static_cast<int>(vars.size());
        SymMatrix J(m, n);
        for (int i = 0; i < m; ++i) {
            for (int j = 0; j < n; ++j) {
                J(i, j) = jc::diff(data[i], vars[j]);
            }
        }
        return J;
    }

    SymMatrix SymMatrix::hessian(const std::vector<std::string>& vars) const {
        if (!isScalar()) JC2_THROW(ValueError, "Hessian requires a scalar (1x1 matrix) (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        int n = static_cast<int>(vars.size());
        SymMatrix H(n, n);
        SymExpr f = data[0];
        std::vector<SymExpr> first_derivs(n);
        for (int i = 0; i < n; ++i) {
            first_derivs[i] = jc::diff(f, vars[i]);
        }
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j <= i; ++j) {
                SymExpr second_deriv = jc::diff(first_derivs[i], vars[j]);
                H(i, j) = second_deriv;
                if (i != j) H(j, i) = second_deriv; // 海森矩阵是对称的
            }
        }
        return H;
    }

    SymMatrix SymMatrix::kroneckerProduct(const SymMatrix& other) const {
        SymMatrix res(rows * other.rows, cols * other.cols);
        for (int i = 0; i < rows; ++i) {
            for (int j = 0; j < cols; ++j) {
                SymExpr a_ij = (*this)(i, j);
                if (isSymZero(a_ij)) continue; // 稀疏优化
                for (int k = 0; k < other.rows; ++k) {
                    for (int l = 0; l < other.cols; ++l) {
                        res(i * other.rows + k, j * other.cols + l) = jc::simplify(a_ij * other(k, l));
                    }
                }
            }
        }
        return res;
    }

    SymMatrix SymMatrix::exp() const {
        if (rows != cols) JC2_THROW(ValueError, "Matrix exponential requires a square matrix (got " + std::to_string(rows) + "x" + std::to_string(cols) + ").");
        try {
            auto [P, D] = diagonalize();
            SymMatrix expD = zeros(rows, cols);
            for (int i = 0; i < rows; ++i) {
                expD(i, i) = SymExpr::makeFunc("exp", std::vector<SymNode*>{D(i, i).ptr});
            }
            return P * expD * P.inverse();
        } catch (const std::exception& e) {
            // 降级方案：对于不可对角化的矩阵，尝试使用泰勒展开（适用于幂零矩阵）
            SymMatrix res = identity(rows);
            SymMatrix term = identity(rows);
            SymMatrix A = *this;
            BigInt fact(1);
            for (int i = 1; i <= rows; ++i) {
                term = term * A;
                fact = fact * BigInt(i);
                SymMatrix term_div = term / SymExpr(fact);
                res = res + term_div;
                
                bool all_zero = true;
                for (int r = 0; r < rows; ++r) {
                    for (int c = 0; c < cols; ++c) {
                        if (!isSymZero(term(r, c))) {
                            all_zero = false;
                            break;
                        }
                    }
                    if (!all_zero) break;
                }
                if (all_zero) return res;
            }
            JC2_THROW(SymbolicError, std::string("Matrix exponential failed (matrix may not be diagonalizable and is not nilpotent). Inner error: ") + e.what());
        }
    }

    // ==========================================
    // CAS 深度联动
    // ==========================================
    SymMatrix SymMatrix::diff(const std::string& var) const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::diff(data[i], var);
        }
        return result;
    }

    SymMatrix SymMatrix::integ(const std::string& var) const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::integrate(data[i], var);
        }
        return result;
    }

    SymMatrix SymMatrix::limit(const std::string& var, const SymExpr& val, const std::string& dir) const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::limit(data[i], var, val, dir);
        }
        return result;
    }

    SymMatrix SymMatrix::subs(const std::string& var, const SymExpr& val) const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::subs(data[i], var, val);
        }
        return result;
    }

    SymMatrix SymMatrix::simplify() const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::simplify(data[i]);
        }
        return result;
    }

    SymMatrix SymMatrix::expand() const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::expand(data[i]);
        }
        return result;
    }

    SymMatrix SymMatrix::evalFloat() const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::evalFloat(data[i]);
        }
        return result;
    }

    SymMatrix SymMatrix::evalValue() const {
        SymMatrix result(rows, cols);
        for (size_t i = 0; i < data.size(); ++i) {
            result.data[i] = jc::evalValue(data[i]);
        }
        return result;
    }

    // ==========================================
    // 格式化输出
    // ==========================================
    void printSymMatrix(std::ostream& out, const SymMatrix& m, bool full) {
        if (m.rows == 0 || m.cols == 0) {
            out << "[]";
            return;
        }

        const int displayRows = full ? m.rows : std::min(m.rows, kMaxPrintMatrixDim);
        const int displayCols = full ? m.cols : std::min(m.cols, kMaxPrintMatrixDim);

        std::vector<std::vector<std::string>> strs(displayRows, std::vector<std::string>(displayCols));
        std::vector<size_t> colWidths(displayCols, 0);

        for (int i = 0; i < displayRows; ++i) {
            for (int j = 0; j < displayCols; ++j) {
                strs[i][j] = m(i, j).toString();
                if (strs[i][j].length() > colWidths[j]) {
                    colWidths[j] = strs[i][j].length();
                }
            }
        }

        if (full) {
            out << "[";
            for (int i = 0; i < m.rows; ++i) {
                for (int j = 0; j < m.cols; ++j) {
                    out << strs[i][j];
                    if (j < m.cols - 1) out << ", ";
                }
                if (i < m.rows - 1) out << "; ";
            }
            out << "]";
        } else {
            int maxRows = displayRows;
            int maxCols = displayCols;
            for (int i = 0; i < maxRows; ++i) {
                out << "[";
                for (int j = 0; j < maxCols; ++j) {
                    size_t padding = colWidths[j] - strs[i][j].length();
                    for (size_t p = 0; p < padding; ++p) out << ' ';
                    out << strs[i][j];
                    if (j < maxCols - 1) out << ", ";
                }
                if (m.cols > maxCols) out << ", ...";
                out << "]";
                if (i < maxRows - 1) out << "\n";
            }
            if (m.rows > maxRows) out << "\n[...]";
        }
    }

    void printSymMatrix(std::ostream& out, const SymMatrix& m, const PrintOptions& options,
                        PrintBudget& budget) {
        if (m.rows == 0 || m.cols == 0) {
            out << "[]";
            return;
        }

        const int maxRows = options.rows > 0 ? std::min(m.rows, options.rows) : m.rows;
        const int maxCols = options.cols > 0 ? std::min(m.cols, options.cols) : m.cols;
        const bool rowsTruncated = maxRows < m.rows;
        const bool colsTruncated = maxCols < m.cols;

        std::vector<std::vector<std::string>> strs(maxRows, std::vector<std::string>(maxCols));
        std::vector<size_t> colWidths(maxCols, 0);
        for (int i = 0; i < maxRows; ++i) {
            for (int j = 0; j < maxCols; ++j) {
                strs[i][j] = m(i, j).toString();
                if (strs[i][j].length() > colWidths[j]) colWidths[j] = strs[i][j].length();
            }
        }

        if (!options.twoDimensional) {
            out << "[";
            for (int i = 0; i < maxRows; ++i) {
                if (i > 0) out << "; ";
                for (int j = 0; j < maxCols; ++j) {
                    if (j > 0) out << ", ";
                    if (!budget.take()) { out << "..."; return; }
                    out << strs[i][j];
                }
                if (colsTruncated) out << ", ...";
            }
            if (rowsTruncated) out << "; ...";
            out << "]";
            return;
        }

        for (int i = 0; i < maxRows; ++i) {
            out << "[";
            for (int j = 0; j < maxCols; ++j) {
                if (j > 0) out << ", ";
                if (!budget.take()) { out << "..."; return; }
                size_t padding = colWidths[j] - strs[i][j].length();
                for (size_t p = 0; p < padding; ++p) out << ' ';
                out << strs[i][j];
            }
            if (colsTruncated) out << ", ...";
            out << "]";
            if (i < maxRows - 1) out << "\n";
        }
        if (rowsTruncated) out << "\n[...]";
    }

    std::ostream& operator<<(std::ostream& out, const SymMatrix& m) {
        printSymMatrix(out, m, false);
        return out;
    }

} // namespace jc
