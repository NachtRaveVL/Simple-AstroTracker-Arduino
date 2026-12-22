#include "Astruino.h"
#include <cassert>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

static void check(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}


// A manually advanced 32-bit Arduino clock makes boundary cases exact and repeatable.
static void testActivationAccounting()
{
    hostSetMillis(500);
    Astruino controller;
    controller.init();
    auto actuator = controller.addCoverMotorRelay(12, 13);
    assert(actuator);
    actuator->setEnableMode(Astro_EnableMode_InOrder);
    AstroActivationHandle handle = actuator->enableActuator(Astro_DirectionMode_Forward, 1.0f, (millis_t)-1, true);
    actuator->update();
    assert(handle.isActive());
    hostAdvanceMillis(100);
    actuator->update();
    assert(handle.getTimeActive() == 100);
    hostAdvanceMillis(50);
    actuator->update();
    assert(handle.getTimeActive() == 150);
    handle.unset();
    actuator->update();
    hostAdvanceMillis(300);
    actuator->update();
    assert(handle.getTimeActive() == 150);
    assert(!actuator->isEnabled());

    hostSetMillis(UINT32_MAX - 49);
    AstroActivationHandle timed = actuator->enableActuator(Astro_DirectionMode_Forward, 1.0f, 100, true);
    actuator->update();
    hostAdvanceMillis(80); // rollover
    actuator->update();
    assert(timed.getTimeLeft() == 20);
    hostAdvanceMillis(20); // exact expiry
    actuator->update();
    assert(timed.isDone() && !timed.isActive());
    assert(timed.getTimeActive() == 100);
    assert(!actuator->isEnabled());

    // A timed dwell at the head of a serial queue holds the output off, then releases it.
    hostSetMillis(UINT32_MAX - 49);
    auto dwell = actuator->AstroActuator::enableActuator(Astro_DirectionMode_Stop, 0.0f, 100, true);
    auto queued = actuator->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100, true);
    actuator->update();
    assert(dwell.isActive() && !actuator->isEnabled() && !queued.isActive());
    hostAdvanceMillis(80);
    actuator->update();
    assert(dwell.getTimeLeft() == 20 && queued.getTimeLeft() == 100 && !actuator->isEnabled());
    hostAdvanceMillis(20);
    actuator->update();
    assert(dwell.isDone() && dwell.getTimeActive() == 100 && !dwell.isActive());
    assert(queued.isActive() && queued.getTimeLeft() == 100 && actuator->isEnabled());

    // A timed stop can also override an already-energized output.
    actuator->setEnableMode(Astro_EnableMode_Lowest);
    hostAdvanceMillis(25);
    auto pause = actuator->AstroActuator::enableActuator(Astro_DirectionMode_Stop, 0.0f, 50, true);
    actuator->update();
    assert(pause.isActive() && !queued.isActive() && !actuator->isEnabled());
    hostAdvanceMillis(50);
    actuator->update();
    assert(pause.isDone() && pause.getTimeActive() == 50);
    assert(queued.isActive() && queued.getTimeLeft() == 75 && actuator->isEnabled());
    hostAdvanceMillis(75);
    actuator->update();
    assert(queued.isDone() && queued.getTimeActive() == 100 && !actuator->isEnabled());

    // An inactive zero-duration request must not stall a nonzero request.
    auto zero = actuator->AstroActuator::enableActuator(Astro_DirectionMode_Stop, 0.0f, 0, true);
    auto next = actuator->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 10, true);
    actuator->update();
    assert(zero.isDone() && !zero.isActive() && next.isActive() && actuator->isEnabled());
    hostAdvanceMillis(10);
    actuator->update();
    assert(next.isDone() && !actuator->isEnabled());
    hostUseRealMillis();
}

static void testMeasurementTimeout()
{
    struct BusySensor : public AstroValueSensor {
        BusySensor() : AstroValueSensor(Astro_SensorType_Temperature) { _isTakingMeasure = true; }
    } sensor;
    hostSetMillis(UINT32_MAX - 1);
    // yield() advances by 2 ms, deliberately missing the 3 ms deadline.
    sensor.yieldForMeasurement(3);
    assert(millis() == 2);
    hostUseRealMillis();
}

static void testCoverIdleAccounting()
{
    hostSetMillis(500);
    Astruino controller;
    controller.init();
    auto mount = controller.addMount(Astro_MountType_Equatorial);
    auto motor = controller.addCoverMotorRelay(8, 9);
    assert(mount && motor);
    auto &cover = mount->getMountCover();
    cover.setActuator(motor);
    cover.setPosition(0.1f);
    cover.setTravelRate(0.1f);
    cover.setTravelTimeout(5.0);
    hostAdvanceMillis(10000); // idle before the new request
    cover.open();
    hostAdvanceMillis(1000); // command requested, but not yet submitted
    cover.update();
    assert(!motor->isEnabled() && !cover.isFaulted() && std::fabs(cover.getPosition() - 0.1f) < 0.001f);
    hostAdvanceMillis(500); // submitted, but not yet energized
    motor->update();
    hostAdvanceMillis(1000);
    cover.update();
    assert(std::fabs(cover.getPosition() - 0.2f) < 0.001f);
    // A competing stop request suspends cover travel; the safety timeout still runs.
    motor->setEnableMode(Astro_EnableMode_Lowest);
    auto pause = motor->enableActuator(Astro_DirectionMode_Stop, 0.0f, 500, true);
    motor->update();
    hostAdvanceMillis(300);
    cover.update();
    assert(!motor->isEnabled() && std::fabs(cover.getPosition() - 0.2f) < 0.001f);
    hostAdvanceMillis(200);
    motor->update();
    assert(pause.isDone() && motor->isEnabled());
    hostAdvanceMillis(1000);
    cover.update();
    assert(std::fabs(cover.getPosition() - 0.3f) < 0.001f);
    cover.stop();
    motor->update();
    hostAdvanceMillis(1000);
    cover.update();
    assert(std::fabs(cover.getPosition() - 0.3f) < 0.001f);
    // A stalled output must fault on wall time, without reporting phantom travel.
    auto hold = motor->enableActuator(Astro_DirectionMode_Stop, 0.0f, (millis_t)-1, true);
    motor->update();
    cover.open();
    cover.update();
    motor->update();
    hostAdvanceMillis(5000);
    cover.update();
    assert(cover.isFaulted() && !motor->isEnabled() && std::fabs(cover.getPosition() - 0.3f) < 0.001f);
    hostUseRealMillis();
}
static void testCoverDirectionalAccounting()
{
    hostSetMillis(500);
    Astruino controller;
    controller.init();
    auto mount = controller.addMount(Astro_MountType_Equatorial);
    auto motor = controller.addCoverMotorRelay(8, 9);
    assert(mount && motor);
    auto &cover = mount->getMountCover();
    cover.setActuator(motor);
    cover.setPosition(0.5f);
    cover.setTravelRate(0.1f);
    motor->setEnableMode(Astro_EnableMode_Lowest);
    cover.open();
    cover.update();
    motor->update();
    // An ordinary higher-priority close command runs for one second.
    auto close = motor->enableActuator(Astro_DirectionMode_Reverse, 1.0f, 1000);
    motor->update();
    hostAdvanceMillis(1000);
    motor->update();
    assert(close.isDone() && motor->getDriveIntensity() > 0.0f);
    hostAdvanceMillis(1000);
    cover.update();
    // One second in each direction leaves the cover at its original position.
    assert(isFPEqual(cover.getPosition(), 0.5f));

    // Stop between cover updates; already completed physical movement must
    // still be included in the estimate.
    hostAdvanceMillis(1000);
    cover.stop();
    motor->update();
    assert(!motor->isEnabled() && isFPEqual(cover.getPosition(), 0.6f));

    // A direction change and a controller suspension must both settle the
    // preceding movement before discarding the previous command.
    cover.open();
    cover.update();
    motor->update();
    hostAdvanceMillis(1000);
    cover.close();
    assert(isFPEqual(cover.getPosition(), 0.7f));
    cover.update();
    motor->update();
    hostAdvanceMillis(500);
    controller.suspend();
    assert(!motor->isEnabled() && isFPEqual(cover.getPosition(), 0.65f));
    hostUseRealMillis();
}

static void testMeasuredAxisLimit()
{
    hostSetMillis(500);
    struct State {
        double position;                                    // Reported axis position, in degrees
        int stops;                                          // Number of driver stop requests

        State() : position(0.0), stops(0) { ; }
    } state;
    Astruino controller;
    controller.init();
    auto mount = controller.addMount(Astro_MountType_SingleAxis);
    auto driver = controller.addCallbackAxisDriver(
        [](void *, double) {},
        [](void *context) { ++static_cast<State *>(context)->stops; },
        &state);
    assert(mount && driver);
    driver->setPositionCallback([](void *context, double *position) {
        *position = static_cast<State *>(context)->position;
        return true;
    });
    mount->setAxisDriver(0, driver);
    mount->setAxisLimits(0, -10.0, 10.0);
    mount->unpark();
    mount->track();
    mount->update();
    assert(!mount->isLimitHit() && state.stops == 0);
    // A measured endpoint is within the initial limit, then the configured
    // travel range is reduced to reflect the new installation.
    state.position = 8.0;
    hostAdvanceMillis(100);
    mount->update();
    mount->setAxisLimits(0, -5.0, 5.0);
    assert(mount->isLimitHit() && state.stops == 1);
    hostAdvanceMillis(100);
    mount->update();
    assert(state.stops == 1);
    hostUseRealMillis();
}

// Normal runtime regression: a running load must retain its rail allocation.
static void testRailSchedulingAndRates()
{
    hostSetMillis(500);
    Astruino controller;
    controller.init();
    auto a = controller.addCoverMotorRelay(5, 6);
    auto b = controller.addCoverMotorRelay(7, 8);
    auto simple = controller.addSimplePowerRail(Astro_RailType_DC12V, 1);
    auto regulated = controller.addRegulatedPowerRail(Astro_RailType_DC12V, 100.0f);
    assert(a && b && simple && regulated);
    a->setParentRail(simple);
    b->setParentRail(simple);
    a->setEnableMode(Astro_EnableMode_InOrder);
    b->setEnableMode(Astro_EnableMode_InOrder);
    auto first = a->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    auto second = b->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    for (int i = 0; i < 5; ++i) {
        a->update(); b->update();
        assert(a->isEnabled() && !b->isEnabled() && simple->getActiveCount() == 1);
        hostAdvanceMillis(20);
    }
    a->update(); b->update();
    assert(!a->isEnabled() && b->isEnabled() && simple->getActiveCount() == 1);
    second.unset(); b->update();
    assert(simple->getActiveCount() == 0);

    a->setContinuousPowerUsage(AstroSingleMeasurement(60.0f, Astro_UnitsType_Power_Wattage));
    b->setContinuousPowerUsage(AstroSingleMeasurement(60.0f, Astro_UnitsType_Power_Wattage));
    regulated->setPowerUnits(Astro_UnitsType_Power_Wattage);
    a->setParentRail(regulated);
    b->setParentRail(regulated);
    first = a->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    second = b->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    for (int i = 0; i < 5; ++i) {
        a->update(); b->update();
        assert(a->isEnabled() && !b->isEnabled());
        assert(regulated->getCapacity() > 0.5f && regulated->getCapacity() < 1.0f);
        hostAdvanceMillis(20);
    }
    a->update(); b->update();
    assert(!a->isEnabled() && b->isEnabled());
    second.unset(); b->update();

    AstroActuatorAttachment attachment(nullptr, 0);
    attachment.setObject(a);
    attachment.setRateMultiplier(0.5f);
    attachment.setupActivation(Astro_DirectionMode_Forward, 1.0f, (millis_t)-1);
    assert(attachment.getTimeLeft() == (millis_t)-1);
    attachment.setupActivation(Astro_DirectionMode_Forward, 1.0f, 100);
    assert(attachment.getTimeLeft() == 50);
    attachment.enableActivation();
    a->update();
    assert(a->isEnabled());
    hostAdvanceMillis(50);
    a->update();
    assert(!a->isEnabled());

    attachment.setupActivation(Astro_DirectionMode_Forward, 1.0f, (millis_t)-1);
    attachment.enableActivation(); a->update();
    assert(a->isEnabled());
    attachment.setObject(b);
    a->update();
    assert(!a->isEnabled());
    attachment.enableActivation(); b->update();
    assert(b->isEnabled());
    // A negligible residual from rate calculations is effectively zero,
    // including for an unlimited binary activation.
    attachment.setRateMultiplier(FLT_EPSILON * 0.5f);
    b->update();
    assert(!b->isEnabled() && attachment.getTimeLeft() == 0);
    attachment.setRateMultiplier(0.5f);
    attachment.enableActivation(); b->update();
    assert(b->isEnabled());
    attachment.setRateMultiplier(0.0f);
    b->update();
    assert(!b->isEnabled());

    auto running = a->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, (millis_t)-1);
    a->update();
    assert(a->isEnabled());
    running = AstroActivation(Astro_DirectionMode_Stop, 0.0f, 50, Astro_ActivationFlags_None);
    a->update();
    assert(!a->isEnabled());
    hostAdvanceMillis(50); a->update();
    assert(running.isDone());

    hostUseRealMillis();
}

// Suspending and editing a populated system must release its output allocations.
static void testControllerLifecycle()
{
    hostSetMillis(500);
    Astruino controller;
    controller.init();
    controller.launch();
    auto a = controller.addCoverMotorRelay(5, 6);
    auto b = controller.addCoverMotorRelay(7, 8);
    auto rail = controller.addSimplePowerRail(Astro_RailType_DC12V, 1);
    assert(a && b && rail);
    a->setParentRail(rail);
    b->setParentRail(rail);
    a->setEnableMode(Astro_EnableMode_InOrder);
    b->setEnableMode(Astro_EnableMode_InOrder);

    auto active = a->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    auto queued = b->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    a->update();
    b->update();
    assert(a->isEnabled() && !b->isEnabled() && rail->getActiveCount() == 1);

    hostAdvanceMillis(30);
    controller.suspend();
    assert(!controller.inOperationalMode());
    assert(!a->isEnabled() && !b->isEnabled() && rail->getActiveCount() == 0);
    assert(active.isDone() && !active.isActive() && active.getTimeActive() == 30);
    assert(queued.isDone() && !queued.isActive() && queued.getTimeActive() == 0);
    hostAdvanceMillis(1000);
    controller.launch();
    a->update();
    b->update();
    assert(!a->isEnabled() && !b->isEnabled());

    // Unregister a running actuator while a second actuator is waiting for the rail.
    active = a->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, (millis_t)-1);
    queued = b->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 100);
    a->update();
    b->update();
    assert(a->isEnabled() && !b->isEnabled());
    hostAdvanceMillis(20);
    assert(controller.unregisterObject(a));
    assert(!controller.objectById(a->getId()));
    assert(!a->isEnabled() && !active.isActive());
    b->update();
    assert(b->isEnabled() && rail->getActiveCount() == 1);
    hostAdvanceMillis(100);
    b->update();
    assert(!b->isEnabled() && rail->getActiveCount() == 0);

    // The same configured actuator can be registered again without resuming
    // the cancelled request or retaining an old rail allocation.
    assert(controller.registerObject(a));
    a->update();
    assert(!a->isEnabled());
    auto restarted = a->AstroActuator::enableActuator(Astro_DirectionMode_Forward, 1.0f, 50);
    a->update();
    assert(a->isEnabled() && restarted.isActive());
    hostAdvanceMillis(50);
    a->update();
    assert(!a->isEnabled());
    // Replace the hardware in its original logical slot while retaining the
    // old object reference for inspection. An explicit rebind must select the
    // replacement, not just compare the two logical keys.
    AstroActuatorAttachment attachment;
    attachment.setObject(a);
    assert(controller.unregisterObject(a));
    auto replacement = controller.addCoverMotorRelay(9, 10);
    assert(replacement && replacement->getKey() == a->getKey());
    replacement->setEnableMode(Astro_EnableMode_InOrder);
    attachment.setObject(replacement);
    assert(attachment.getObject().get() == replacement.get());
    attachment.setupActivation(Astro_DirectionMode_Forward, 1.0f, 50);
    attachment.enableActivation();
    replacement->update();
    assert(replacement->isEnabled() && !a->isEnabled());
    hostAdvanceMillis(50);
    replacement->update();
    assert(!replacement->isEnabled());

    controller.suspend();
    hostUseRealMillis();
}

// Stop an in-progress park, then resume after a long idle interval.
// Driver motion must be budgeted only from the new movement command.
static void testMountSuspension()
{
    hostSetMillis(500);
    Astruino controller;
    controller.init();
    controller.launch();
    auto mount = controller.addMount(Astro_MountType_SingleAxis);
    auto driver = controller.addMountAxisStepper(10, 11, 12, 100.0, 100.0, false, false);
    assert(mount && driver);
    mount->setAxisDriver(0, driver);
    mount->setParkPosition(10.0);
    mount->unpark();
    mount->park();
    mount->update();
    hostAdvanceMillis(100);
    mount->update();
    double position = 0.0;
    assert(driver->getPositionDegrees(&position));
    assert(position > 0.0 && position < 10.0 && digitalRead(12) == HIGH);

    controller.suspend();
    assert(!mount->isParking() && !mount->isTracking());
    assert(digitalRead(12) == LOW && isFPEqual(driver->getTargetDegrees(), position));

    hostAdvanceMillis(10000);
    controller.launch();
    mount->park();
    mount->update();
    double restartedPosition = 0.0;
    assert(driver->getPositionDegrees(&restartedPosition));
    assert(isFPEqual(restartedPosition, position));
    hostAdvanceMillis(100);
    mount->update();
    assert(driver->getPositionDegrees(&restartedPosition));
    assert(isFPEqual(restartedPosition, position + 0.1) && digitalRead(12) == HIGH);
    assert(controller.unregisterObject(mount));
    assert(!mount->isParking() && digitalRead(12) == LOW);

    // The ordinary 32-bit millisecond rollover must not reset a live step budget.
    hostSetMillis(UINT32_MAX - 49);
    driver->setPositionDegrees(0.0);
    driver->setTargetDegrees(10.0);
    hostAdvanceMillis(50);
    driver->update();
    assert(driver->getPositionDegrees(&position) && isFPEqual(position, 0.05));
    hostAdvanceMillis(100);
    driver->update();
    assert(driver->getPositionDegrees(&position) && isFPEqual(position, 0.15));
    driver->stop();

    controller.suspend();
    hostUseRealMillis();
}

int main()
{
    testControllerLifecycle();
    testMountSuspension();
    testRailSchedulingAndRates();
    testCoverDirectionalAccounting();
    testMeasuredAxisLimit();
    testActivationAccounting();
    testCoverIdleAccounting();
    testMeasurementTimeout();

    AstroValueSensor temperature(Astro_SensorType_Temperature,
                                 Astro_UnitsType_Raw_1, 0, 0.5);
    AstroCalibrationData temperatureCalibration(temperature.getId(), Astro_UnitsType_Temperature_Celsius);
    temperatureCalibration.setFromTwoPoints(0.0, -20.0, 1.0, 80.0);
    temperature.setUserCalibrationData(&temperatureCalibration);
    check(temperature.getUserCalibrationData() == &temperatureCalibration,
          "value sensor accepts user calibration data without controller ownership");
    check(temperature.takeMeasurement(true), "calibrated value sensor measures");
    const AstroMeasurement *temperatureMeasurementBase = temperature.getMeasurement();
    const AstroSingleMeasurement *temperatureMeasurement = static_cast<const AstroSingleMeasurement *>(temperatureMeasurementBase);
    check(temperatureMeasurement->value > 29.9 && temperatureMeasurement->value < 30.2,
          "sensor calibration is applied once");
    check(temperatureMeasurement->units == Astro_UnitsType_Temperature_Celsius,
          "calibrated sensor reports engineering units");

    Astruino controller;
    controller.init();

    auto limitSwitch = controller.addLimitSwitch(4, true);
    check(limitSwitch != nullptr, "factory creates binary limit switch");
    check(limitSwitch->isBinaryClass() && !limitSwitch->isDigitalClass(),
          "limit switch uses binary sensor class instead of digital protocol class");

    auto motor = SharedPtr<AstroRelayMotorActuator>(new AstroRelayMotorActuator(
        AstroDigitalPin(2, Astro_PinMode_Digital_Output, false),
        AstroDigitalPin(3, Astro_PinMode_Digital_Output, false),
        Astro_ActuatorType_Cover, 0));

    AstroActivationHandle motorForward(motor, Astro_DirectionMode_Forward, 1.0f);
    motor->update();
    check(digitalRead(2) == HIGH && digitalRead(3) == LOW,
          "relay motor drives forward output");
    motorForward.unset();
    AstroActivationHandle motorReverse(motor, Astro_DirectionMode_Reverse, 1.0f);
    motor->update();
    check(digitalRead(2) == LOW && digitalRead(3) == HIGH,
          "relay motor drives reverse output");
    motorReverse.unset();
    motor->update();
    check(digitalRead(2) == LOW && digitalRead(3) == LOW,
          "relay motor releases both outputs");

    auto arbitrationActuator = SharedPtr<AstroActuator>(new AstroActuator(Astro_ActuatorType_Cover, 1));
    AstroActivationHandle forwardRequest(arbitrationActuator, Astro_DirectionMode_Forward, 0.4f);
    AstroActivationHandle reverseRequest(arbitrationActuator, Astro_DirectionMode_Reverse, 0.8f);
    arbitrationActuator->setEnableMode(Astro_EnableMode_Highest);
    arbitrationActuator->update();
    check(isFPEqual(arbitrationActuator->getDriveIntensity(), 0.4f),
          "highest activation mode compares signed drive intensity like Hydro/Helio");
    arbitrationActuator->setEnableMode(Astro_EnableMode_Lowest);
    arbitrationActuator->update();
    check(isFPEqual(arbitrationActuator->getDriveIntensity(), -0.8f),
          "lowest activation mode compares signed drive intensity like Hydro/Helio");
    arbitrationActuator->setEnableMode(Astro_EnableMode_InOrder);
    arbitrationActuator->update();
    check(isFPEqual(arbitrationActuator->getDriveIntensity(), 0.4f),
          "in-order activation mode selects first request");
    forwardRequest.unset();
    arbitrationActuator->update();
    check(isFPEqual(arbitrationActuator->getDriveIntensity(), -0.8f),
          "in-order activation mode advances after first request is removed");

    auto timedActuator = SharedPtr<AstroActuator>(new AstroActuator(Astro_ActuatorType_Cover, 2));
    timedActuator->setEnableMode(Astro_EnableMode_InOrder);
    AstroActivationHandle timedFirst(timedActuator, Astro_DirectionMode_Forward, 0.5f, 100);
    AstroActivationHandle timedSecond(timedActuator, Astro_DirectionMode_Forward, 0.7f, 100);
    timedActuator->update();
    check(timedFirst.isActive() && !timedSecond.isActive(),
          "serial activation only starts the selected handle");
    millis_t waitingDuration = timedSecond.getTimeLeft();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    timedActuator->update();
    check(timedSecond.getTimeLeft() == waitingDuration,
          "waiting serial activation does not consume duration");

    AstroStepDirAxisDriver stepper(
        AstroDigitalPin(5, Astro_PinMode_Digital_Output, false),
        AstroDigitalPin(6, Astro_PinMode_Digital_Output, false),
        AstroDigitalPin(7, Astro_PinMode_Digital_Output, true),
        10.0, 10000.0);
    stepper.setPositionDegrees(0.0);
    stepper.setTargetDegrees(1.0);
    stepper.update();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    stepper.update();
    double positionDegrees = 0.0;
    check(stepper.getPositionDegrees(&positionDegrees), "stepper reports axis position");
    check(positionDegrees > 0.0 && positionDegrees <= 1.0, "stepper advances toward target");
    check(digitalRead(6) == HIGH, "stepper forward target selects forward direction");

    auto controllerTemperature = controller.addTemperatureSensor(A0, 10);
    check(controllerTemperature != nullptr, "factory creates controller temperature sensor");
    AstroCalibrationData controllerCalibration(controllerTemperature->getId(), Astro_UnitsType_Temperature_Celsius);
    controllerCalibration.setFromTwoPoints(0.0, -20.0, 1.0, 80.0);
    controllerTemperature->setUserCalibrationData(&controllerCalibration);
    check(controllerTemperature->getUserCalibrationData() != nullptr &&
          controllerTemperature->getUserCalibrationData() != &controllerCalibration,
          "controller owns copied calibration data like Hydro/Helio");
    check(controller.getUserCalibrationData(controllerTemperature->getKey()) == controllerTemperature->getUserCalibrationData(),
          "sensor calibration resolves through controller calibration store");
    auto mount = controller.addMount(Astro_MountType_Equatorial);
    check(mount != nullptr, "factory creates mount");
    auto coverMotor = controller.addCoverMotorRelay(8, 9);
    check(coverMotor != nullptr, "factory creates cover relay motor");
    mount->getMountCover().setActuator(coverMotor);
    mount->getMountCover().setPosition(0.5f);
    mount->getMountCover().open();
    mount->getMountCover().update();
    coverMotor->update();
    check(digitalRead(8) == HIGH && digitalRead(9) == LOW,
          "cover open command drives forward relay");
    mount->getMountCover().close();
    mount->getMountCover().update();
    coverMotor->update();
    check(digitalRead(8) == LOW && digitalRead(9) == HIGH,
          "cover close command drives reverse relay");

    auto mountStepper = controller.addMountAxisStepper(10, 11, 12, 100.0, 2000.0);
    check(mountStepper != nullptr, "factory creates STEP/DIR mount driver");
    mount->setAxisDriver(0, mountStepper);
    check(mount->getAxisDriver(0) == mountStepper, "mount keeps axis-driver attachment");

    std::cout << "PASS Astruino hardware" << std::endl;
    return 0;
}
