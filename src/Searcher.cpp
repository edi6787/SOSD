// ======= Searcher.cpp =======

#include "Searcher.h"

#include <algorithm>
#include <cmath>
#include <iterator>

// ======= Searcher (공통) =======

Searcher::Searcher(DataFile& file)
    : file(file), first(0), last(0)
{
}

void Searcher::build()
{
    first = file.keyAt(0);
    last = file.keyAt(file.keyCount() - 1);
}

SearchResult Searcher::find(int64_t key)
{
    // 쿼리마다 같은 조건에서 읽기 횟수를 세기 위해, 이전 쿼리에서 기억한 블록을 버립니다.
    file.clearCache();
    file.resetReadCount();

    SearchResult result = { false, 0, 0 };

    // 첫 키보다 작거나 마지막 키보다 크면 파일을 읽지 않고 바로 "없음"
    // (음수와 uint32 범위를 넘는 값도 여기서 걸러집니다.)
    if (key < static_cast<int64_t>(first) || key > static_cast<int64_t>(last))
    {
        return result;
    }
    uint32_t target = static_cast<uint32_t>(key);

    // 첫 키와 같으면 위치 0 (빌드에서 이미 읽은 값이라 파일을 읽지 않음)
    if (target == first)
    {
        result.found = true;
        result.position = 0;
        return result;
    }

    // 여기서는 첫 키 < target <= 마지막 키
    uint64_t position = lowerBound(target);
    result.found = (file.keyAt(position) == target);
    result.position = position;
    result.blockReads = file.readCount();
    return result;
}

// ======= BinarySearcher =======

uint64_t BinarySearcher::lowerBound(uint32_t target)
{
    // a[0] < target이므로 답은 [1, n - 1] 안에 있습니다.
    uint64_t lo = 1;
    uint64_t hi = file.keyCount() - 1;
    while (lo < hi)
    {
        uint64_t mid = lo + (hi - lo) / 2;
        if (file.keyAt(mid) < target)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return lo;
}

// ======= InterpolationSearcher =======

void InterpolationSearcher::build()
{
    Searcher::build();

    // 키가 촘촘한 파일(키 개수 / 키 폭 > 0.5)이면 기준점 재사용을 쓰지 않습니다.
    //   dense ≈ 0.99, sparse ≈ 0.05
    uint64_t keySpan = static_cast<uint64_t>(last) - static_cast<uint64_t>(first);
    useAnchors = !(file.keyCount() * 2 > keySpan);

    // 기준점은 파일 양 끝 두 개로 시작합니다.
    anchors.clear();
    anchors[first] = 0;
    addAnchor(last, file.keyCount() - 1);
}

uint64_t InterpolationSearcher::lowerBound(uint32_t target)
{
    // 촘촘한 파일: 파일 전체 (0, n - 1]에서 찾습니다. 양 끝 키는 빌드에서 읽어 둔 첫 키·마지막 키입니다.
    if (!useAnchors)
    {
        return lowerBoundBetween(0, first, file.keyCount() - 1, last, target);
    }

    // 1. target 이상인 첫 기준점 hiIt와 그 바로 앞 기준점 loIt를 찾습니다 (메모리, 읽기 없음).
    //    첫 키 < target <= 마지막 키이고 두 키 모두 기준점이므로 둘 다 항상 있습니다.
    auto hiIt = anchors.lower_bound(target);
    auto loIt = std::prev(hiIt);

    // 2. 두 기준점 사이 (lo 위치, hi 위치]에서 보간 탐색합니다.
    //    a[lo 위치] = lo 키 < target <= hi 키 = a[hi 위치]
    uint64_t position = lowerBoundBetween(loIt->second, loIt->first,
                                          hiIt->second, hiIt->first, target);

    // 3. 결과 (위치, 키)를 다음 쿼리의 기준점으로 기억합니다.
    //    a[position]은 Searcher::find가 존재 확인에 어차피 읽는 값이라 읽기 횟수가 늘지 않습니다.
    //    (여기서 먼저 읽어 두면 find의 keyAt은 기억한 블록에서 가져옵니다.)
    //    a[position - 1] < target <= a[position]이므로, 이 위치는 키 a[position]의 lower bound이기도 합니다.
    addAnchor(file.keyAt(position), position);
    return position;
}

void InterpolationSearcher::addAnchor(uint32_t key, uint64_t position)
{
    // 같은 키가 여러 위치에 있으면(중복 키) 더 앞 위치를 남깁니다.
    // 어느 위치든 그 위치의 키가 key이므로 범위 조건은 항상 맞고, 앞 위치가 범위를 더 좁힙니다.
    auto result = anchors.emplace(key, position);
    if (!result.second && position < result.first->second)
    {
        result.first->second = position;
    }
}

uint64_t InterpolationSearcher::lowerBoundBetween(uint64_t lo, uint32_t loKey,
                                                  uint64_t hi, uint32_t hiKey, uint32_t target)
{
    // 불변 조건: a[lo] = loKey < target <= hiKey = a[hi], 답은 (lo, hi] 안에 있음
    // 양 끝의 키 값(loKey, hiKey)은 이미 읽은 값이라 예측에 쓸 때 파일을 읽지 않습니다.
    bool nextIsBinary = false;   // 폴백: 다음 한 번은 가운데 위치를 읽을지
    int probes = 0;              // 지금까지 읽은 횟수 (폴백 판단은 두 번째 읽기부터)

    while (hi - lo > 1)
    {
        // 1. 읽을 위치 고르기 (lo와 hi 사이, 양 끝 제외)
        uint64_t probe;
        double expectedError = 0.0;   // 예측 위치의 예상 오차 σ (칸 수)
        if (nextIsBinary)
        {
            probe = lo + (hi - lo) / 2;
        }
        else
        {
            // 예측 위치 = lo + (target - loKey) / (hiKey - loKey) × (hi - lo)
            // 키 차이 × 위치 차이는 32비트를 넘으므로 double로 계산합니다.
            // 불변 조건 때문에 hiKey > loKey이므로 0으로 나누지 않습니다.
            double ratio = static_cast<double>(target - loKey) / static_cast<double>(hiKey - loKey);
            probe = lo + static_cast<uint64_t>(ratio * static_cast<double>(hi - lo));
            probe = std::max(probe, lo + 1);
            probe = std::min(probe, hi - 1);

            // 예상 오차 σ = √( m × x(1 - x) × (1 - m / U) )
            //   m = 위치 수 (hi - lo), U = 키 폭 (hiKey - loKey), x = ratio
            //   키가 빈틈없이 연속이면 m = U라 σ = 0, sparse(m/U ≈ 0.05)는 수천 칸
            double m = static_cast<double>(hi - lo);
            double fill = m / static_cast<double>(hiKey - loKey);
            double variance = m * ratio * (1.0 - ratio) * std::max(0.0, 1.0 - fill);
            expectedError = std::sqrt(variance);
        }

        // 2. probe가 든 블록을 읽고, 그 블록에서 (lo, hi) 안에 있는 구간 [s, e]를 봅니다.
        //    보간 읽기는 probe를 가운데에 둔 블록 2개(8KB)를 한 번에 읽습니다. (폴백의 가운데 읽기는 4KB)
        //    8KB 읽기는 4KB와 시간이 거의 같아(NVMe 측정 47us), 같은 비용으로 맞힐 확률이 높아집니다.
        //    - dense: 첫 예측 오차가 1블록 미만이라 거의 항상 1번에 끝납니다.
        //    - sparse: 첫 읽기 적중률이 오르고, 빗나가도 두 번째 8KB 읽기에서 거의 확실히 끝납니다.
        uint64_t block = file.blockOfKey(probe);
        uint64_t firstBlock = block;
        uint64_t endBlock = block;

        // 예측이 확실하면 4KB 하나만 읽습니다:
        //   probe에서 블록 경계까지의 거리가 예상 오차의 2배(+2칸 여유)보다 크면 답은 이 블록 안에 있을 것입니다.
        //   경계가 (lo, hi) 밖이면 답이 그쪽으로 넘어갈 수 없으므로 거리를 따지지 않습니다.
        //   (실제 SOSD dense처럼 σ ≈ 0이면 항상 4KB → 웜 캐시에서 복사량이 절반)
        bool confident = false;
        if (!nextIsBinary)
        {
            double margin = 2.0 * expectedError + 2.0;
            uint64_t blockFirst = file.firstIndexInBlock(block);
            uint64_t blockLast = file.lastIndexInBlock(block);
            bool startSafe = (blockFirst <= lo + 1) || (static_cast<double>(probe - blockFirst) > margin);
            bool endSafe = (blockLast >= hi - 1) || (static_cast<double>(blockLast - probe) > margin);
            confident = startSafe && endSafe;
        }

        if (!nextIsBinary && !confident)
        {
            // probe가 블록 앞쪽 절반이면 (앞 블록, probe 블록), 뒤쪽 절반이면 (probe 블록, 다음 블록)
            uint64_t offsetInBlock = (DataFile::HEADER_BYTES + probe * DataFile::KEY_BYTES) % DataFile::BLOCK_BYTES;
            if (offsetInBlock < DataFile::BLOCK_BYTES / 2 && block > 0)
            {
                firstBlock = block - 1;
            }
            if (firstBlock >= file.lastBlock() && firstBlock > 0)
            {
                firstBlock = file.lastBlock() - 1;   // 파일 끝에서는 마지막 두 블록
            }
            file.loadBlockPair(firstBlock);
            endBlock = std::min(firstBlock + 1, file.lastBlock());
        }
        uint64_t s = std::max(file.firstIndexInBlock(firstBlock), lo + 1);
        uint64_t e = std::min(file.lastIndexInBlock(endBlock), hi - 1);
        uint32_t sKey = file.keyAt(s);   // s와 e는 방금 읽은 블록 안이라 읽기는 1번
        uint32_t eKey = file.keyAt(e);

        // 3. 블록의 첫 키·마지막 키와 비교해 범위를 줄입니다.
        uint64_t oldSize = hi - lo;
        if (eKey < target)
        {
            lo = e;              // 답은 블록 뒤쪽
            loKey = eKey;
        }
        else if (sKey >= target)
        {
            hi = s;              // 답은 블록 앞쪽 (s 포함)
            hiKey = sKey;
        }
        else
        {
            // a[s] < target <= a[e]: 답이 방금 읽은 블록(들) 안에 있음
            return lowerBoundInBlock(s, e, target);
        }

        // 4. 폴백 판단: 보간 뒤 범위가 절반보다 크게 남았으면 다음 한 번은 이분 탐색
        //    단, 첫 번째 읽기 뒤에는 판단하지 않습니다.
        //    첫 읽기 직후에는 범위 한쪽이 아직 파일 끝이라, 예측이 정답 바로 옆 블록으로
        //    살짝 빗나가기만 해도 범위가 절반보다 크게 남습니다. 이때 가운데로 가면
        //    정답과 먼 블록을 한 번 헛되이 읽으므로, 다음 한 번은 보간을 그대로 이어 갑니다.
        if (nextIsBinary)
        {
            nextIsBinary = false;
        }
        else
        {
            nextIsBinary = (++probes >= 2) && (hi - lo) > oldSize / 2;
        }
    }

    return hi;
}

uint64_t InterpolationSearcher::lowerBoundInBlock(uint64_t s, uint64_t e, uint32_t target)
{
    // 불변 조건: a[s] < target <= a[e]. [s, e]는 기억한 블록 안이라 keyAt은 파일을 읽지 않습니다.
    uint64_t lo = s;
    uint64_t hi = e;
    while (hi - lo > 1)
    {
        uint64_t mid = lo + (hi - lo) / 2;
        if (file.keyAt(mid) < target)
        {
            lo = mid;
        }
        else
        {
            hi = mid;
        }
    }
    return hi;
}

// ======= SparseIndexSearcher =======

SparseIndexSearcher::SparseIndexSearcher(DataFile& file, uint64_t sampleCount)
    : InterpolationSearcher(file), requestedSamples(sampleCount < 2 ? 2 : sampleCount)
{
}

void SparseIndexSearcher::build()
{
    Searcher::build();   // 첫 키, 마지막 키

    const uint64_t n = file.keyCount();
    const uint64_t k = std::min(requestedSamples, n);   // 키보다 많이 뽑을 수는 없음

    positions.clear();
    keys.clear();
    positions.reserve(k);
    keys.reserve(k);

    // 위치 0부터 n - 1까지 같은 간격으로 k개를 뽑습니다. (첫 키·마지막 키 포함)
    // j × (n - 1)은 64비트 안에 들어갑니다 (k, n 모두 2^32 미만).
    for (uint64_t j = 0; j < k; ++j)
    {
        uint64_t position = (k == 1) ? 0 : j * (n - 1) / (k - 1);
        uint32_t key;
        if (j == 0)
        {
            key = first;            // 이미 읽은 값
        }
        else if (j == k - 1)
        {
            key = last;             // 이미 읽은 값
        }
        else
        {
            key = file.keyAt(position);
        }
        positions.push_back(position);
        keys.push_back(key);
    }
}

uint64_t SparseIndexSearcher::lowerBound(uint32_t target)
{
    // 1. 인덱스에서 target 이상인 첫 샘플 j를 찾습니다 (메모리 이분 탐색, 읽기 없음).
    //    keys[0] = 첫 키 < target <= 마지막 키 = keys[k - 1]이므로 1 <= j <= k - 1입니다.
    size_t j = std::lower_bound(keys.begin(), keys.end(), target) - keys.begin();

    // 2. 구간 (positions[j - 1], positions[j]] 안에 답이 있습니다.
    //    keys[j - 1] < target <= keys[j]
    return lowerBoundBetween(positions[j - 1], keys[j - 1], positions[j], keys[j], target);
}
