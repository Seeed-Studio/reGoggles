from setuptools import setup

package_name = 'regoggles_ros2'

setup(
    name=package_name,
    version='0.1.0',
    packages=[package_name],
    data_files=[
        ('share/ament_index/resource_index/packages',
         ['resource/' + package_name]),
        ('share/' + package_name, ['package.xml']),
        ('share/' + package_name + '/config', ['config/regoggles.yaml']),
        ('share/' + package_name + '/launch', ['launch/regoggles.launch.py']),
    ],
    install_requires=['setuptools'],
    zip_safe=True,
    maintainer='reGoggles',
    maintainer_email='dev@regoggles.local',
    description='ROS2 bridge for reGoggles',
    license='Apache-2.0',
    tests_require=['pytest'],
    entry_points={
        'console_scripts': [
            'imu_node = regoggles_ros2.imu_node:main',
            'camera_node = regoggles_ros2.camera_node:main',
            'audio_node = regoggles_ros2.audio_node:main',
            'control_node = regoggles_ros2.control_node:main',
            'health_node = regoggles_ros2.health_node:main',
        ],
    },
)