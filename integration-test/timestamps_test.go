package integrationtest

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"pyroscope-dotnet-integration-test/dockertest"
	"pyroscope-dotnet-integration-test/require"
)

// The last release whose v2 compaction keeps one profile per (series,
// timestamp) and drops the others. 2.5.0 stopped doing that, so with a newer
// image this test could not see the loss; the control in compact guards
// against such an update.
const deduplicatingPyroscopeImage = "grafana/pyroscope:2.4.5@sha256:eddd9a0150428110d06e2dc3bd72aceba0704945326f5d1540dbf8c139706ede"

const (
	cpuProfileTypeID = "process_cpu:cpu:nanoseconds:cpu:nanoseconds"
	// Level 0 blocks are compacted in batches of this size.
	compactionBatch = 20
)

// Two instances with identical series labels start within the same upload
// interval. If the profiler aligns timestamps to the interval, their profiles
// have equal timestamps, and compaction drops the profiles of one instance.
func TestProfileTimestamps(t *testing.T) {
	prepareTimestampsApp(t)
	t.Run("default interval", func(t *testing.T) {
		t.Parallel()
		runProfileTimestampsTest(t, 15*time.Second, nil)
	})
	t.Run("custom interval", func(t *testing.T) {
		t.Parallel()
		runProfileTimestampsTest(t, 10*time.Second, map[string]string{"DD_PROFILING_UPLOAD_PERIOD": "10"})
	})
}

func runProfileTimestampsTest(t *testing.T, interval time.Duration, extraEnv map[string]string) {
	// Blocks with the server's own profiles can share the shard of this test, and
	// their age can then cut a compaction batch short, even between the control profiles.
	server := startPyroscopeImage(t, dockertest.CreateNetwork(t), deduplicatingPyroscopeImage, "-self-profiling.disable-push=true")
	service := fmt.Sprintf("timestamps-%s", interval)

	// Start both instances in the same wall-clock interval, but at different times.
	receivers := []*pushReceiver{startPushReceiver(t), startPushReceiver(t)}
	// The series of both instances are identical, but the stacks tell them apart.
	endpoints := []string{"/instance/a", "/instance/b"}
	markers := []string{"InstanceWorkload.WorkA", "InstanceWorkload.WorkB"}
	apps := make([]*timestampsApp, len(receivers))
	now := time.Now()
	time.Sleep(now.Truncate(interval).Add(interval + time.Second).Sub(now))
	for i, receiver := range receivers {
		if i > 0 {
			time.Sleep(300 * time.Millisecond)
		}
		apps[i] = startTimestampsApp(t, service, receiver.url, extraEnv)
	}
	for i, app := range apps {
		app.waitReady(t)
		generateLoad(t, app.url+endpoints[i])
	}

	// The first upload is at most one interval after the start.
	time.Sleep(time.Until(apps[1].ready.Add(3*interval + 2*time.Second)))
	uploads := [][]*cpuProfile{receivers[0].stop(t), receivers[1].stop(t)}

	// Keep going after a failed check: with affected profilers this shows both
	// the equal timestamps and the resulting loss.
	seen := make(map[time.Time]int)
	for i, profiles := range uploads {
		checkProfileTimes(t, i, profiles, apps[i], interval)
		for _, p := range profiles {
			if other, ok := seen[p.start]; ok && other != i {
				t.Errorf("both instances uploaded a profile with timestamp %s", p.start)
			}
			seen[p.start] = i
		}
	}

	// Forward the uploads only now, so that all profiles can be queried before
	// any of them is compacted.
	for _, receiver := range receivers {
		receiver.forward(t, server)
	}
	before := queryFrames(t, server, service, markers...)
	compact(t, server, service)
	after := queryFrames(t, server, service, markers...)
	for i, marker := range markers {
		t.Logf("%s: %s before compaction, %s after", marker, time.Duration(before[i]), time.Duration(after[i]))
		if before[i] == 0 {
			t.Errorf("%s: no samples", marker)
		}
		if after[i] != before[i] {
			t.Errorf("%s: compaction dropped %s of %s", marker, time.Duration(before[i]-after[i]), time.Duration(before[i]))
		}
	}
}

// checkProfileTimes compares the uploaded time ranges with the actual collection.
func checkProfileTimes(t *testing.T, instance int, profiles []*cpuProfile, app *timestampsApp, interval time.Duration) {
	t.Helper()
	const slack = 2 * time.Second
	// On Windows, time.Now lags behind the clock of the profiler by up to one
	// timer tick (about 16ms).
	const clockLag = 50 * time.Millisecond
	if len(profiles) < 3 {
		t.Fatalf("instance %d uploaded %d CPU profiles, want at least 3", instance, len(profiles))
	}
	first := profiles[0].start
	if first.Before(app.launched) || first.After(app.ready) {
		t.Errorf("instance %d: first profile starts at %s, but the app started between %s and %s",
			instance, first, app.launched.UTC(), app.ready.UTC())
	}
	for i, p := range profiles {
		t.Logf("instance %d: %s + %s", instance, p.start.Format(time.RFC3339Nano), p.duration)
		if p.duration > interval+slack || i > 0 && p.duration < interval-slack {
			t.Errorf("instance %d: profile %d covers %s, interval is %s", instance, i, p.duration, interval)
		}
		if end := p.start.Add(p.duration); end.After(p.received.Add(clockLag)) || p.received.Sub(end) > slack {
			t.Errorf("instance %d: profile %d ends at %s, but was received at %s", instance, i, end, p.received.UTC())
		}
		if i > 0 && !p.start.Equal(profiles[i-1].start.Add(profiles[i-1].duration)) {
			t.Errorf("instance %d: profile %d does not start where the previous one ends", instance, i)
		}
	}
}

// timestampsApp is an instance of the rideshare app. Profiling started
// between launched and ready.
type timestampsApp struct {
	url             string
	launched, ready time.Time
}

// prepareTimestampsApp does the slow part of the start in advance.
func prepareTimestampsApp(t *testing.T) {
	t.Helper()
	if runtime.GOOS == "windows" {
		publishRideshare(t, envDotnetVersion())
		return
	}
	ensureProfilerImage(t, envLibcType())
	buildAppImage(t, envLibcType(), envDotnetVersion(), false)
}

// startTimestampsApp does not wait until the app is ready.
func startTimestampsApp(t *testing.T, service, serverAddress string, extraEnv map[string]string) *timestampsApp {
	t.Helper()
	app := &timestampsApp{launched: time.Now()}
	if runtime.GOOS == "windows" {
		app.url, _ = launchHostApp(t, envDotnetVersion(), false, service, serverAddress, extraEnv)
		return app
	}
	env := map[string]string{
		"REGION":                     "us-east",
		"PYROSCOPE_APPLICATION_NAME": service,
		"PYROSCOPE_SERVER_ADDRESS":   serverAddress,
	}
	for k, v := range extraEnv {
		env[k] = v
	}
	var extraHosts []string
	if host := hostDockerInternalExtraHost(t); host != "" {
		extraHosts = []string{host}
	}
	c := dockertest.StartContainer(t, dockertest.ContainerRequest{
		Image:        rideshareImageTag(envLibcType(), envDotnetVersion(), false),
		Platform:     dockerPlatform(),
		Env:          env,
		ExtraHosts:   extraHosts,
		ExposedPorts: []string{"5000/tcp"},
	})
	app.url = fmt.Sprintf("http://%s", c.HostPort(t, "5000/tcp"))
	return app
}

func (a *timestampsApp) waitReady(t *testing.T) {
	t.Helper()
	client := &http.Client{Timeout: 2 * time.Second}
	require.Eventually(t, func() bool {
		resp, err := client.Get(a.url + "/healthz")
		if err != nil {
			return false
		}
		_ = resp.Body.Close()
		return resp.StatusCode == http.StatusOK
	}, 2*time.Minute, 100*time.Millisecond, "app is not ready")
	a.ready = time.Now()
}

// generateLoad requests the URL again and again until the test ends.
func generateLoad(t *testing.T, url string) {
	t.Helper()
	ctx := t.Context()
	go func() {
		client := &http.Client{Timeout: 30 * time.Second}
		for ctx.Err() == nil {
			if resp, err := client.Get(url); err == nil {
				_ = resp.Body.Close()
			}
		}
	}()
}

// cpuProfile is the time range of an uploaded CPU profile.
type cpuProfile struct {
	start    time.Time
	duration time.Duration
	received time.Time
}

type pushRequest struct {
	uri    string
	header http.Header
	body   []byte
}

// pushReceiver accepts uploads in place of the server and keeps the CPU profiles.
type pushReceiver struct {
	url string
	srv *http.Server

	mu       sync.Mutex
	stopped  bool
	requests []pushRequest
	profiles []*cpuProfile
	err      error
}

func startPushReceiver(t *testing.T) *pushReceiver {
	t.Helper()
	r := &pushReceiver{}
	listener, err := net.Listen("tcp", "0.0.0.0:0")
	require.NoError(t, err)
	r.srv = &http.Server{Handler: http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		received := time.Now()
		body, err := io.ReadAll(req.Body)
		var profiles []*cpuProfile
		if err == nil {
			profiles, err = decodeCPUProfiles(body, received)
		}
		r.mu.Lock()
		defer r.mu.Unlock()
		if r.stopped {
			return
		}
		if err != nil {
			r.err = err
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		// The other profile types come in separate requests. Without them, all
		// profiles fit in one compaction batch.
		if len(profiles) > 0 {
			r.requests = append(r.requests, pushRequest{uri: req.URL.RequestURI(), header: req.Header.Clone(), body: body})
			r.profiles = append(r.profiles, profiles...)
		}
	})}
	go func() { _ = r.srv.Serve(listener) }()
	t.Cleanup(func() { _ = r.srv.Close() })
	r.url = fmt.Sprintf("http://%s:%d", testHostname(), listener.Addr().(*net.TCPAddr).Port)
	return r
}

// stop ignores later uploads and returns the previous ones in time order.
func (r *pushReceiver) stop(t *testing.T) []*cpuProfile {
	t.Helper()
	r.mu.Lock()
	defer r.mu.Unlock()
	r.stopped = true
	require.NoError(t, r.err)
	slices.SortStableFunc(r.profiles, func(a, b *cpuProfile) int { return a.start.Compare(b.start) })
	return r.profiles
}

// forward sends the last uploads to the server. If the app was slow to start,
// there are too many for one compaction batch with those of the other instance
// and the control.
func (r *pushReceiver) forward(t *testing.T, server string) {
	t.Helper()
	const limit = (compactionBatch - 2) / 2
	for _, request := range r.requests[max(0, len(r.requests)-limit):] {
		req, err := http.NewRequest(http.MethodPost, server+request.uri, bytes.NewReader(request.body))
		require.NoError(t, err)
		req.Header = request.header
		post(t, req)
	}
}

func post(t *testing.T, req *http.Request) {
	t.Helper()
	resp, err := http.DefaultClient.Do(req)
	require.NoError(t, err)
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		body, _ := io.ReadAll(resp.Body)
		t.Fatalf("%s: HTTP %d: %s", req.URL.Path, resp.StatusCode, body)
	}
}

// decodeCPUProfiles returns the time ranges of the CPU profiles in a
// push.v1.PushRequest.
func decodeCPUProfiles(request []byte, received time.Time) ([]*cpuProfile, error) {
	var profiles []*cpuProfile
	err := protoFields(request, func(field int, _ uint64, series []byte) error {
		if field != 1 { // PushRequest.series
			return nil
		}
		isCPU := false
		var raw [][]byte
		err := protoFields(series, func(field int, _ uint64, message []byte) error {
			switch field {
			case 1: // RawProfileSeries.labels
				var name, value string
				err := protoFields(message, func(field int, _ uint64, text []byte) error {
					switch field {
					case 1: // LabelPair.name
						name = string(text)
					case 2: // LabelPair.value
						value = string(text)
					}
					return nil
				})
				isCPU = isCPU || name == "__name__" && value == "process_cpu"
				return err
			case 2: // RawProfileSeries.samples
				return protoFields(message, func(field int, _ uint64, profile []byte) error {
					if field == 1 { // RawSample.raw_profile
						raw = append(raw, profile)
					}
					return nil
				})
			}
			return nil
		})
		if err != nil || !isCPU {
			return err
		}
		for _, profile := range raw {
			p := &cpuProfile{received: received}
			err := protoFields(profile, func(field int, value uint64, _ []byte) error {
				switch field {
				case 9: // Profile.time_nanos
					p.start = time.Unix(0, int64(value)).UTC()
				case 10: // Profile.duration_nanos
					p.duration = time.Duration(value)
				}
				return nil
			})
			if err != nil {
				return err
			}
			profiles = append(profiles, p)
		}
		return nil
	})
	return profiles, err
}

// protoFields calls f for each field of a protobuf message: with value for
// varints, with data for length-delimited fields.
func protoFields(message []byte, f func(field int, value uint64, data []byte) error) error {
	errMalformed := errors.New("malformed protobuf message")
	varint := func() (uint64, error) {
		value, n := binary.Uvarint(message)
		if n <= 0 {
			return 0, errMalformed
		}
		message = message[n:]
		return value, nil
	}
	for len(message) > 0 {
		tag, err := varint()
		if err != nil {
			return err
		}
		value, err := varint()
		if err != nil {
			return err
		}
		var data []byte
		switch tag & 7 {
		case 0:
		case 2:
			if value > uint64(len(message)) {
				return errMalformed
			}
			data, message = message[:value], message[value:]
		default:
			return fmt.Errorf("unexpected protobuf wire type %d", tag&7)
		}
		if err := f(int(tag>>3), value, data); err != nil {
			return err
		}
	}
	return nil
}

// compact returns once the blocks written so far are compacted.
func compact(t *testing.T, server, service string) {
	t.Helper()
	const first, second = "compaction_control_first", "compaction_control_second"
	// Control: two different profiles of one series with equal timestamps. The
	// server accepts both, and compaction has to drop one of them.
	timestamp := time.Now()
	pushControl(t, server, service, first, timestamp)
	pushControl(t, server, service, second, timestamp)
	remaining := func() int {
		n := 0
		for _, value := range queryFrames(t, server, service, first, second) {
			if value > 0 {
				n++
			}
		}
		return n
	}
	if n := remaining(); n != 2 {
		t.Fatalf("control before compaction: got %d profiles, want 2", n)
	}
	// Sequential pushes land in separate level 0 blocks of the same shard, and
	// blocks are batched in order. This completes the batch with the control.
	for i := 1; i <= compactionBatch; i++ {
		pushControl(t, server, service, "compaction_filler", timestamp.Add(time.Duration(i)))
	}
	require.Eventually(t, func() bool { return remaining() == 1 }, time.Minute, time.Second,
		"compaction kept both control profiles: this test needs a server that drops duplicates, %s does not", deduplicatingPyroscopeImage)
}

func pushControl(t *testing.T, server, service, function string, timestamp time.Time) {
	t.Helper()
	query := url.Values{
		"name":       {service + `{role=control}`},
		"from":       {strconv.FormatInt(timestamp.UnixNano(), 10)},
		"until":      {strconv.FormatInt(timestamp.Add(time.Second).UnixNano(), 10)},
		"format":     {"folded"},
		"sampleRate": {"100"},
		"spyName":    {"integration-test"},
	}
	req, err := http.NewRequest(http.MethodPost, server+"/ingest?"+query.Encode(), strings.NewReader(function+" 1\n"))
	require.NoError(t, err)
	post(t, req)
}

// queryFrames returns the CPU time of the stacks with each of the frames.
func queryFrames(t *testing.T, server, service string, frames ...string) []int64 {
	t.Helper()
	collapsed, err := queryProfile(t, server, fmt.Sprintf(`{service_name=%q}`, service), cpuProfileTypeID)
	require.NoError(t, err)
	totals := make([]int64, len(frames))
	for _, line := range strings.Split(strings.TrimSpace(collapsed), "\n") {
		for i, frame := range frames {
			if !strings.Contains(line, frame) {
				continue
			}
			value, err := strconv.ParseInt(line[strings.LastIndexByte(line, ' ')+1:], 10, 64)
			require.NoError(t, err)
			totals[i] += value
		}
	}
	return totals
}
